// SPDX-License-Identifier: GPL-3.0-or-later
#include "art_iidb.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "art_keep.h"
#include "storage_paths.h"

namespace Eden::ArtIiDb {

namespace Art = BackgroundArt;
using ArtFetch::Fetched;
using IiDb::Image;

namespace {

void Say(std::uint64_t title_id, const std::string& what) {
    std::fprintf(stderr, "[Tengu] background art: %016llX iiDB: %s\n", static_cast<unsigned long long>(title_id), what.c_str());
}

std::string Check(const Image& picture, Art::Kind kind) {
    return Art::CheckPicture(picture.rgba.data(), picture.width, picture.height, kind);
}

} // namespace

const IiDb::Game* Game::List() {
    if (!std::exchange(listed_, true)) {
        const std::string note = Art::IiDbNotePath(Eden::CoversDir(), id_);
        if (!again_ && Art::RecentMiss(note, Art::kIiDb, now_)) return nullptr;
        const std::optional<std::string> answer = ArtFetch::ListIiDb(id_, name_, stop_);
        if (!answer) return nullptr;
        (void)Art::WriteMiss(note, Art::kIiDb, now_);
        game_ = IiDb::ReadGame(*answer, name_, id_);
        Say(id_, !game_ ? "no game of this name" :
                          "game " + std::to_string(game_->id) + " \"" + game_->name + "\": " + std::to_string(game_->banners.size()) + " banners, " +
                              std::to_string(game_->heroes.size()) + " heroes, " +
                              std::to_string(game_->logos.size()) + " logos, " + std::to_string(game_->boxart.size()) + " box arts");
    }
    return game_ ? &*game_ : nullptr;
}

std::vector<Art::Candidate> Game::Backgrounds() {
    return List() ? IiDb::Backgrounds(*game_) : std::vector<Art::Candidate>{};
}

void Game::Ordered(const std::vector<Art::Candidate>& candidates) {
    banners_.clear();
    for (const Art::Candidate& one : candidates)
        if (IiDb::IsBanner(one.url)) banners_.push_back(one.url);
}

bool Game::Load(const std::string& url, Image* picture) {
    if (silent_ || stop_) return false;
    std::string encoded;
    // No key and no signature goes to the CDN, and no redirect is followed.
    const Fetched got = ArtFetch::Get(url, {}, stop_, &encoded, true);
    silent_ = got == Fetched::offline;
    // Its pictures did not come: the list is asked for again at the next start, not after 14 days.
    if (silent_ || stop_) (void)std::remove(Art::IiDbNotePath(Eden::CoversDir(), id_).c_str());
    return got == Fetched::ok && ArtKeep::Decode(encoded, picture);
}

void Game::Shown(const std::string& url, const Image& picture) {
    if (!IiDb::IsBanner(url)) return;
    int width = 0, height = 0;
    Art::KeptCardSize(picture.width, picture.height, IiDb::kCardWidth, &width, &height);
    base_ = pe::gfx::fill_resize(picture, width, height);
    base_url_ = url;
}

void Game::Used(Art::ArtPick& pick, int index, std::size_t count, const std::string& url) const {
    pick = {};
    pick.pick = index;
    pick.picks = static_cast<int>(count);
    pick.url = url;
    pick.at = now_;
    pick.order = Art::kOrder;
    pick.made = Art::kMade;
}

bool Game::Square(Art::ArtPick& pick) {
    if (!List() || game_->boxart.empty() || !IiDb::Loads(game_->boxart.front())) return false;
    Image picture;
    if (!Load(game_->boxart.front().url, &picture)) return false;
    if (const std::string why = Check(picture, Art::kSquare); !why.empty()) {
        Say(id_, "box art not used: " + why);
        return false;
    }
    if (!ArtKeep::Keep(picture, Art::SquarePath(Eden::CoversDir(), id_, Art::kIiDb), Art::kSquare)) return false;
    Used(pick, 0, game_->boxart.size(), game_->boxart.front().url);
    return true;
}

bool Game::Card(Art::ArtPick& pick, const std::string& behind) {
    if (!List() || game_->logos.empty()) return false;
    if (base_.empty()) {
        std::vector<std::string> from;
        if (IiDb::IsBanner(behind)) from.push_back(behind);
        from.insert(from.end(), banners_.begin(), banners_.end());
        if (banners_.empty())
            for (const IiDb::Shot& shot : game_->banners)
                if (IiDb::Loads(shot)) from.push_back(shot.url);
        for (std::size_t i = 0; i < std::min(IiDb::kLooks, from.size()) && base_.empty(); ++i) {
            Image picture;
            if (!Load(from[i], &picture)) continue;
            if (Check(picture, Art::kBackground).empty() && IiDb::LooksReal(picture.rgba.data(), picture.width, picture.height))
                Shown(from[i], picture);
        }
    }
    if (base_.empty()) return false;
    constexpr std::size_t kLogos = 3; // tried at most
    for (std::size_t i = 0; i < std::min(kLogos, game_->logos.size()); ++i) {
        Image logo;
        if (!IiDb::Loads(game_->logos[i]) || !Load(game_->logos[i].url, &logo)) continue;
        logo = IiDb::TrimLogo(logo);
        if (IiDb::MakeCard(base_, logo).width == 0) continue;
        const bool saved = pe::gfx::save_tga(Art::CardPath(Eden::CoversDir(), id_, Art::kIiDb), base_);
        base_ = {}; // (the logo is on it)
        if (!saved) return false;
        Art::ForgetAsked(Eden::CoversDir(), id_, Art::kCard, pick);
        Used(pick, 0, 1, base_url_);
        Say(id_, "a card made of a banner and logo [" + std::to_string(i) + "]; SteamGridDB is asked again later");
        return true;
    }
    Say(id_, "no logo that fits: no card made");
    return false;
}

Fetched TakeBackground(std::uint64_t title_id, const std::string& url, const std::atomic<bool>& stop) {
    std::string encoded;
    if (const Fetched got = ArtFetch::Get(url, {}, stop, &encoded, true); got != Fetched::ok) return got;
    Image picture;
    return ArtKeep::Decode(encoded, &picture) && ArtKeep::Keep(picture, Art::ArtPath(Eden::CoversDir(), title_id, Art::kIiDb), Art::kBackground)
               ? Fetched::ok : Fetched::missing;
}

void AskAboutMade(std::uint64_t title_id, Art::ArtPick& pick, const std::string& made_url) {
    const std::string covers = Eden::CoversDir();
    std::vector<std::pair<std::string, Image>> two{{pick.url, {}}, {made_url, {}}};
    if (pe::gfx::load_tga(Art::CardPath(covers, title_id, Art::kSteamGridDb), &two[0].second) &&
        pe::gfx::load_tga(Art::CardPath(covers, title_id, Art::kIiDb), &two[1].second))
        ArtKeep::Ask(title_id, Art::kCard, pick, two);
    pick.unsure = false;
}

} // namespace Eden::ArtIiDb
