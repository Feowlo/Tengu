// SPDX-License-Identifier: GPL-3.0-or-later
// Which picture goes behind Home, of all that SteamGridDB (heroes) and iiDB (banners, heroes) have for a game. Each is
// judged by its small copy alone:
//
//   colours    how like the game's own icon it is (art_rank.h); a picture without a logo need not be more than so much
//   company    how many others show the same scene, whichever site they are on: official art comes in many copies
//   less       for much white, for flat areas, for hardly anything to see, and for what the site itself says against it
//
// Banners are 16:9 and heroes about 3:1, so two pictures are compared by strips of a hero's shape, and the best pair counts.
// The scene that wins is taken from a banner when there is one: it fills the screen without being cut. Of copies that are
// almost the same, a clearly sharper one is taken. When the best
// is not clearly ahead of another scene, the player is asked. Set on 17 games, and tried on 15 others.
//
// Pure: art_agree_check.cpp runs it on a PC.
#pragma once

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "art_rank.h"

namespace Eden::ArtAgree {

// At most this many small copies are fetched from one site, and at most so many of them are iiDB's heroes when it has more.
inline constexpr int kLooked = 24, kLookedHeroes = 6;
inline constexpr std::size_t kAsked = 3; // different scenes the player is asked about, at most

enum class From { grid_hero, banner, hero }; // SteamGridDB's; iiDB's two kinds

struct Look {
    bool known = false; // its small copy was there
    bool usable = true; // no: it cannot be loaded or shown, and only counts as company
    From from = From::grid_hero;
    int wide = 0;       // how many of its pixels lie across the screen when it fills it (Across); 0: not known
    int marks = 0;      // SteamGridDB: BackgroundArt::ScoreCandidate's; iiDB: its likes
    float colours = 0.0f, white = 0.0f, flat = 0.0f, detail = 0.0f;
    ArtRank::Shares tones{};
    std::vector<std::vector<float>> strips;
};

inline Look LookAt(const ArtRank::Shares& icon, From from, int marks, const unsigned char* rgba, int width, int height) {
    Look look;
    look.from = from;
    look.marks = marks;
    if (!rgba || width < 60 || height < 20) return look;
    look.known = true;
    look.tones = ArtRank::Colours(ArtRank::Resize(rgba, width, height, 64, 64));
    look.colours = ArtRank::Common(icon, look.tones);
    look.detail = ArtRank::Detail(rgba, width, height, 8.0f);
    const ArtRank::Small small = ArtRank::Resize(rgba, width, height, 184, 60);
    int white = 0, flat = 0;
    for (int y = 0; y < small.height; ++y)
        for (int x = 0; x < small.width; ++x) {
            const float* p = small.at(x, y);
            white += std::min({p[0], p[1], p[2]}) > 235.0f;
            if (x == 0) continue;
            const float* q = small.at(x - 1, y);
            flat += std::abs(0.299f * (p[0] - q[0]) + 0.587f * (p[1] - q[1]) + 0.114f * (p[2] - q[2])) < 1.2f;
        }
    look.white = static_cast<float>(white) / static_cast<float>(small.width * small.height);
    look.flat = static_cast<float>(flat) / static_cast<float>((small.width - 1) * small.height);
    const int strip = std::max(1, width * 206 / 640); // a hero's height
    const int places = height <= strip + 4 ? 1 : 5;
    for (int i = 0; i < places; ++i) {
        const int top = places == 1 ? 0 : (height - strip) * i / (places - 1);
        look.strips.push_back(ArtRank::Resize(rgba + static_cast<std::size_t>(top) * width * 4, width, std::min(strip, height), 92, 30).rgb);
        ArtRank::Level(look.strips.back());
    }
    return look;
}

inline float Alike(const Look& a, const Look& b) {
    float most = -1.0f;
    for (const auto& u : a.strips)
        for (const auto& v : b.strips) most = std::max(most, ArtRank::Alike(u, v));
    return most;
}

// A 1280x720 banner has 1280 pixels across the screen, a 1920x620 hero, cut to 16:9, 1102. More than the screen has are no use.
inline int Across(int width, int height, int output) { return std::min({width, height * 16 / 9, output}); }

struct Choice {
    std::vector<int> order;  // places in the list, best first: those known and usable
    std::vector<int> scenes; // the best picture of each of the best scenes, at most kAsked; the first is the one to show
    bool sure = false;       // no: the player is asked which of `scenes`
    std::vector<float> worth; // of each in the list
};

inline Choice Choose(const std::vector<Look>& looks) {
    constexpr float kOtherScene = 0.55f, kSameScene = 0.72f; // Alike's: below, two scenes; from there on, one
    constexpr float kWorth = 0.95f, kAhead = 0.12f;          // a sure one is worth so much, and so far ahead of the next scene
    constexpr float kBannerLess = 0.35f;                     // a banner of the scene may be worth so much less
    constexpr float kSamePicture = 0.85f, kCopyLess = 0.20f; // from there on it is the same picture; a sharper copy may be worth so much less
    constexpr std::size_t kCompany = 4;
    const int count = static_cast<int>(looks.size());
    std::vector<float> alike(looks.size() * looks.size(), 1.0f);
    const auto pair = [&](int a, int b) -> float& { return alike[static_cast<std::size_t>(a) * looks.size() + static_cast<std::size_t>(b)]; };
    const auto at = [&](int i) -> const Look& { return looks[static_cast<std::size_t>(i)]; };
    int top = 0;
    // (Without iiDB's among them, heroes that have a logo after all, and so the icon's colours, are held back more: tried alone,
    // the weights for both sites put 4 of those first in 32 games.)
    bool any = false, grids_alone = true;
    for (int i = 0; i < count; ++i) {
        if (!at(i).known) continue;
        if (at(i).from == From::grid_hero) top = any ? std::max(top, at(i).marks) : at(i).marks, any = true;
        else grids_alone = false;
        for (int k = 0; k < i; ++k)
            if (at(k).known) pair(i, k) = pair(k, i) = Alike(at(i), at(k));
    }
    Choice choice;
    choice.worth.assign(looks.size(), 0.0f);
    const auto worth = [&](int i) -> float& { return choice.worth[static_cast<std::size_t>(i)]; };
    for (int i = 0; i < count; ++i) {
        const Look& look = at(i);
        if (!look.known) continue;
        std::vector<float> company;
        for (int k = 0; k < count; ++k)
            if (k != i && at(k).known) company.push_back(pair(i, k));
        std::sort(company.rbegin(), company.rend());
        company.resize(std::min(company.size(), kCompany));
        float value = 0.0f;
        for (const float one : company) value += one / static_cast<float>(kCompany); // (fewer than kCompany is less company)
        const bool grid = look.from == From::grid_hero;
        value += std::min(look.colours, !grid ? 0.90f : grids_alone ? 0.72f : 0.80f);
        value -= 2.0f * std::max(0.0f, look.white - (grids_alone ? 0.0f : 0.10f)) + 0.6f * std::max(0.0f, look.flat - 0.35f) + (look.detail < 0.12f ? 2.0f : 0.0f);
        if (grid) value += std::max(-0.25f, 0.012f * static_cast<float>(look.marks - top)) - (look.marks < top - 25 ? 1.0f : 0.0f);
        else value += std::min(0.1f, 0.03f * static_cast<float>(look.marks));
        worth(i) = value;
        if (look.usable) choice.order.push_back(i);
    }
    std::stable_sort(choice.order.begin(), choice.order.end(), [&](int a, int b) { return worth(a) > worth(b); });
    const auto other = [&](int a, int b) { return pair(a, b) < kOtherScene && ArtRank::Common(at(a).tones, at(b).tones) < ArtRank::kSameColours; };
    const auto apart = [&](int i, const std::vector<int>& from) { return std::all_of(from.begin(), from.end(), [&](int k) { return other(i, k); }); };
    std::vector<int> best;
    for (const int i : choice.order)
        if (best.size() < kAsked && apart(i, best)) best.push_back(i);
    if (best.empty()) return choice;
    for (const int i : best) {
        int shown = i;
        for (const int k : choice.order) // (best first)
            if (at(k).from == From::banner && pair(k, i) >= kSameScene && worth(k) > worth(i) - kBannerLess) {
                shown = k;
                break;
            }
        // The banners first: a sharper hero only when no banner is.
        const int first = shown;
        for (const bool banners : {true, false}) {
            for (const int k : choice.order)
                if ((at(k).from == From::banner) == banners && pair(k, first) >= kSamePicture && worth(k) > worth(first) - kCopyLess && at(first).wide > 0 &&
                    at(k).wide * 10 >= at(first).wide * 13 && at(k).wide > at(shown).wide)
                    shown = k;
            if (shown != first) break;
        }
        // A banner can be near two of them: one scene is never offered twice.
        if (!apart(shown, choice.scenes)) shown = i;
        if (apart(shown, choice.scenes)) choice.scenes.push_back(shown);
    }
    choice.sure = worth(best[0]) >= kWorth && (best.size() < 2 || worth(best[0]) - worth(best[1]) >= kAhead);
    return choice;
}

} // namespace Eden::ArtAgree
