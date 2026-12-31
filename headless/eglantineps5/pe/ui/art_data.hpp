// Tengu - Launcher: what the screens know of a game's art (Services::game_art, art_question).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pe::ui
{

// A game's art as Game settings > Art shows it (headless/background_art.h). Two kinds: the
// background (a clean wide picture, kind 0) and the card (its key art with its name, kind 1).
struct ArtSide
{
    enum class Source : std::uint8_t
    {
        none,     // no picture: Home shows the card or the cover blurred
        automatic,// SteamGridDB's, picked by its score, or iiDB's
        chosen,   // the same, picked by the player (Try another, Keep this one): never replaced
        uploaded, // the player's, sent from a phone or a PC
        folder,   // the player's, in the covers folder (it comes before everything)
    };
    Source source = Source::none;
    bool iidb = false; // automatic or chosen, and it is iiDB's (or the card made of iiDB's)
    std::string path; // what Home shows; empty: none
    int pick = 0;     // SteamGridDB's candidate shown (0: the best scored) of `picks` that passed
    int picks = 0;
    std::string author; // who made the picture from SteamGridDB, "" when not said
    bool unsure = false; // its best candidates scored too close to call: the player is asked
    std::string folder_names; // the names it may have in the covers folder ("0100...-card.jpg or .png")
};
// A game SteamGridDB has under a name close to this one's (an unclear match): the player picks.
struct ArtGameChoice
{
    std::uint64_t id = 0;
    std::string name;
    int year = 0;          // 0 when not given
    bool verified = false; // checked by SteamGridDB's moderators
};
struct GameArt
{
    bool downloads = false;   // Download game art is on and a SteamGridDB key is set
    bool busy = false;        // Try another, a game chosen or a reset at work
    std::uint64_t game = 0;   // the SteamGridDB game, 0 while none is known
    std::string game_name;
    bool game_chosen = false; // by the player
    std::vector<ArtGameChoice> choices; // an unclear match: what to choose from
    std::string why;          // the matching's last word ("no game of this name")
    std::string folder;       // the covers folder, for the names in it
    ArtSide sides[2];         // background, card
    std::string message;      // the last action's outcome ("Another card is shown.")
    bool message_warning = false;
    unsigned serial = 0;      // changes with each outcome: the page says it once
    // The automatic choice is not sure: its game is unclear, or pictures score too close.
    bool needs_choice() const
    {
        return (game == 0 && !choices.empty()) || (sides[0].unsure && sides[0].source == ArtSide::Source::automatic) ||
               (sides[1].unsure && sides[1].source == ArtSide::Source::automatic);
    }
};
// Pictures of a game that are as good as each other: the player is asked which (art_question.cpp).
struct ArtQuestion
{
    int kind = 0;                      // 0 the background, 1 the card
    std::vector<std::string> pictures; // small ones, the one shown now first; empty: nothing to ask
};

} // namespace pe::ui
