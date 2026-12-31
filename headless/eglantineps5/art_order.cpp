// SPDX-License-Identifier: GPL-3.0-or-later
#include "art_order.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "art_agree.h"
#include "art_fetch.h"
#include "art_keep.h"
#include "art_rank.h"
#include "iidb_art.h"

namespace Eden::ArtOrder {

namespace Art = BackgroundArt;
using ArtFetch::Fetched;
using pe::gfx::Image;

namespace {

// (SteamGridDB's are 850 pixels wide, iiDB's 640, and have some 50 kB.)
constexpr std::size_t kSmallBytes = 2u << 20;
constexpr int kSmallSide = 1280;

bool Read(const std::string& encoded, Image* picture) {
    return encoded.size() <= kSmallBytes && ArtKeep::Decode(encoded, picture, kSmallSide);
}

// One site's small copies; once it does not answer it is not asked for more of them.
class SmallCopies {
public:
    SmallCopies(bool no_redirect, const std::atomic<bool>& stop) : no_redirect_(no_redirect), stop_(stop) {}
    bool Load(const std::string& url, std::string* encoded, Image* picture) {
        if (url.empty() || silent_ || stop_) return false;
        const Fetched got = ArtFetch::Get(url, {}, stop_, encoded, no_redirect_);
        silent_ = got == Fetched::offline;
        return got == Fetched::ok && Read(*encoded, picture);
    }

private:
    const bool no_redirect_;
    const std::atomic<bool>& stop_;
    bool silent_ = false;
};

} // namespace

bool Cards(std::vector<Art::Candidate>& candidates, const std::string& icon_path, bool server, const std::atomic<bool>& stop, Asked* tied) {
    Image picture;
    if (candidates.size() < 2 || icon_path.empty() || !pe::gfx::load_tga(icon_path, &picture) || picture.empty()) return false;
    const ArtRank::Icon icon = ArtRank::LookAtIcon(picture.rgba.data(), picture.width, picture.height);
    SmallCopies site(server, stop);
    std::vector<std::string> seen(candidates.size());
    std::vector<ArtRank::Banner> banners(candidates.size());
    std::vector<int> scores;
    int known = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        scores.push_back(candidates[i].score);
        if (i >= static_cast<std::size_t>(ArtRank::kLooked) || !site.Load(Art::SmallCopyUrl(candidates[i].url), &seen[i], &picture)) continue;
        banners[i] = ArtRank::LookAtBanner(icon, picture.rgba.data(), picture.width, picture.height);
        known += banners[i].known;
    }
    if (known < 2) return false;
    std::vector<int> alike;
    std::vector<Art::Candidate> ordered;
    const std::vector<int> order = ArtRank::Order(banners, scores, &alike);
    for (const int i : alike)
        if (Read(seen[static_cast<std::size_t>(i)], &picture)) tied->emplace_back(candidates[static_cast<std::size_t>(i)].url, std::move(picture));
    for (const int i : order) ordered.push_back(std::move(candidates[static_cast<std::size_t>(i)]));
    candidates = std::move(ordered);
    return true;
}

bool Backgrounds(std::vector<Art::Candidate>& candidates, const std::string& icon_path, bool server, const std::atomic<bool>& stop,
                 bool another, Asked* tied) {
    Image picture;
    if (candidates.size() < 2 || icon_path.empty() || !pe::gfx::load_tga(icon_path, &picture) || picture.empty()) return false;
    const ArtRank::Shares icon = ArtRank::Colours(ArtRank::Resize(picture.rgba.data(), picture.width, picture.height, 64, 64));
    SmallCopies grid(server, stop), iidb(true, stop);
    std::vector<std::string> seen(candidates.size()); // as they came: a few are shown to the player
    std::vector<ArtAgree::Look> looks(candidates.size());
    int known = 0, heroes = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const Art::Candidate& one = candidates[i];
        const bool ours = IiDb::IsLink(one.url);
        if (!ours && ++heroes > ArtAgree::kLooked) continue;
        if (ours ? !iidb.Load(one.small, &seen[i], &picture)
                 : !grid.Load(Art::SmallCopyUrl(one.url), &seen[i], &picture) && !grid.Load(Art::SmallCopyUrl(one.url, true), &seen[i], &picture)) continue;
        looks[i] = ArtAgree::LookAt(icon, !ours ? ArtAgree::From::grid_hero : IiDb::IsBanner(one.url) ? ArtAgree::From::banner : ArtAgree::From::hero,
                                    ours ? one.votes : one.score, picture.rgba.data(), picture.width, picture.height);
        looks[i].usable = one.width <= IiDb::kLargestSide && one.height <= IiDb::kLargestSide &&
                          (one.width == 0 || one.height == 0 || Art::CheckShape(one.width, one.height, Art::kBackground).empty());
        looks[i].wide = ArtAgree::Across(one.width, one.height, ArtKeep::OutputWidth());
        known += looks[i].known;
    }
    if (known < 2 || stop) return false;
    const ArtAgree::Choice choice = ArtAgree::Choose(looks);
    if (choice.scenes.empty()) return false;
    // The one to show, then the best that is left; the ones without a small copy come last.
    std::vector<int> order(choice.scenes.begin(), another ? choice.scenes.end() : choice.scenes.begin() + 1);
    const auto add = [&](int i) {
        if (std::find(order.begin(), order.end(), i) == order.end()) order.push_back(i);
    };
    for (const int i : choice.order) add(i);
    for (int i = 0; i < static_cast<int>(looks.size()); ++i)
        if (!looks[static_cast<std::size_t>(i)].known) add(i);
    if (!choice.sure)
        for (const int i : choice.scenes)
            if (Read(seen[static_cast<std::size_t>(i)], &picture)) tied->emplace_back(candidates[static_cast<std::size_t>(i)].url, std::move(picture));
    std::vector<Art::Candidate> ordered;
    for (const int i : order) {
        ordered.push_back(std::move(candidates[static_cast<std::size_t>(i)]));
        ordered.back().score = static_cast<int>(std::lround(100.0f * choice.worth[static_cast<std::size_t>(i)]));
    }
    candidates = std::move(ordered);
    std::fprintf(stderr, "[Tengu] background art: %d small copies compared: %s, %zu scenes\n", known,
                 choice.sure ? "one is clearly ahead" : "not sure", choice.scenes.size());
    return true;
}

} // namespace Eden::ArtOrder
