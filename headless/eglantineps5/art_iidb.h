// SPDX-License-Identifier: GPL-3.0-or-later
// A game's pictures from iiDB (iidb_art.h): its list from the project's art server, the pictures from iiDB's CDN. Whatever
// goes wrong, nothing is kept and the game goes on as without iiDB. Art thread only.
#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

#include "art_fetch.h"
#include "background_art.h"
#include "iidb_art.h"

namespace Eden::ArtIiDb {

// One game, for as long as its art is looked for: the list is asked for when it is first needed, at most once, and not
// within kMissRetryDays of the last time (`again`: the player asked).
class Game {
public:
    Game(std::uint64_t title_id, const std::string& name, std::time_t now, bool again, const std::atomic<bool>& stop)
        : id_(title_id), name_(name), now_(now), again_(again), stop_(stop) {}

    // What it has for behind Home (IiDb::Backgrounds): weighed and tried together with SteamGridDB's (eden_services.cpp).
    std::vector<BackgroundArt::Candidate> Backgrounds();
    // The order those were found to have: a card is made of the best banner.
    void Ordered(const std::vector<BackgroundArt::Candidate>& candidates);
    // `url` whole. false: it did not come (`Silent`: because its CDN does not answer) or is no picture.
    bool Load(const std::string& url, IiDb::Image* picture);
    bool Silent() const { return silent_; }
    // This one is behind Home now: a card is made of it when it is a banner.
    void Shown(const std::string& url, const IiDb::Image& picture);

    // Each keeps the picture and says so in `pick`; false: iiDB has none that fits, or is not to be asked.
    bool Square(BackgroundArt::ArtPick& pick);
    bool Card(BackgroundArt::ArtPick& pick, const std::string& behind); // made of a banner (`behind`, if it is one) and the logo

private:
    const IiDb::Game* List();
    void Used(BackgroundArt::ArtPick& pick, int index, std::size_t count, const std::string& url) const;

    const std::uint64_t id_;
    const std::string& name_;
    const std::time_t now_;
    const bool again_;
    const std::atomic<bool>& stop_;
    bool listed_ = false;
    bool silent_ = false; // the CDN does not answer: no more of this game's
    std::optional<IiDb::Game> game_;
    std::vector<std::string> banners_; // best first, once Ordered
    IiDb::Image base_; // the banner a card is made of, at a card's size
    std::string base_url_;
};

// The background at `url`, one of iiDB's, loaded and kept.
ArtFetch::Fetched TakeBackground(std::uint64_t title_id, const std::string& url, const std::atomic<bool>& stop);

// SteamGridDB has a card now for a game with a made one (from `made_url`): it is used, and the player chooses.
void AskAboutMade(std::uint64_t title_id, BackgroundArt::ArtPick& pick, const std::string& made_url);

} // namespace Eden::ArtIiDb
