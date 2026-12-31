// SPDX-License-Identifier: GPL-3.0-or-later
// Which of SteamGridDB's banners fits a game best. The site has no mark for a game's official art, and nearly all its
// pictures have no votes, so the first of its list was as good as chance. Every game brings its own icon, though:
//
//   colours    the banner's shares of twelve hues, and of dark, grey and white, against the icon's
//   layout     the icon's drawing looked for in the banner, at four sizes
//   company    of those with the icon's colours, the one most of the others look like: a changed version (another
//              name, a mod) is alone, the official art comes in many copies
//
// and a banner with a console's strip or logo on it comes after all without. Pure: small copies of the pictures in, the
// order out. The numbers were set on 17 games with 5 to 45 banners each.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace Eden::ArtRank {

// At most this many small copies are fetched for one game.
inline constexpr int kLooked = 24;
// Two this near each other are as good as the same.
inline constexpr float kClose = 0.08f;

struct Small {
    int width = 0, height = 0;
    std::vector<float> rgb; // 0..255, top row first
    const float* at(int x, int y) const { return &rgb[(static_cast<std::size_t>(y) * width + x) * 3]; }
};

// The mean of what lies under each of its pixels.
inline Small Resize(const unsigned char* rgba, int width, int height, int to_width, int to_height) {
    Small out{to_width, to_height, std::vector<float>(static_cast<std::size_t>(to_width) * to_height * 3)};
    for (int y = 0; y < to_height; ++y)
        for (int x = 0; x < to_width; ++x) {
            const int x0 = x * width / to_width, x1 = std::max(x0 + 1, (x + 1) * width / to_width);
            const int y0 = y * height / to_height, y1 = std::max(y0 + 1, (y + 1) * height / to_height);
            double sum[3]{};
            for (int v = y0; v < y1; ++v)
                for (int u = x0; u < x1; ++u)
                    for (int i = 0; i < 3; ++i) sum[i] += rgba[(static_cast<std::size_t>(v) * width + u) * 4 + i];
            for (int i = 0; i < 3; ++i)
                out.rgb[(static_cast<std::size_t>(y) * to_width + x) * 3 + i] = static_cast<float>(sum[i] / ((x1 - x0) * (y1 - y0)));
        }
    return out;
}

// How much there is to see: the share of places in a small copy that differ by more than `by` from the one beside or below.
inline float Detail(const unsigned char* rgba, int width, int height, float by) {
    const Small small = Resize(rgba, width, height, 96, 54);
    int differ = 0;
    for (int y = 0; y + 1 < small.height; ++y)
        for (int x = 0; x + 1 < small.width; ++x) {
            const float *here = small.at(x, y), *beside = small.at(x + 1, y), *below = small.at(x, y + 1);
            float most = 0.0f;
            for (int i = 0; i < 3; ++i) most = std::max({most, std::abs(here[i] - beside[i]), std::abs(here[i] - below[i])});
            differ += most > by;
        }
    return static_cast<float>(differ) / static_cast<float>((small.width - 1) * (small.height - 1));
}

using Shares = std::array<float, 15>;

inline Shares Colours(const Small& picture) {
    Shares shares{};
    const std::size_t count = picture.rgb.size() / 3;
    for (std::size_t n = 0; n < count; ++n) {
        const float r = picture.rgb[n * 3] / 255.0f, g = picture.rgb[n * 3 + 1] / 255.0f, b = picture.rgb[n * 3 + 2] / 255.0f;
        const float top = std::max({r, g, b}), span = top - std::min({r, g, b});
        if (top <= 0.2f || span <= top * 0.25f) {
            shares[top <= 0.33f ? 12 : top < 0.75f ? 13 : 14] += 1.0f;
            continue;
        }
        float hue = top == r ? (g - b) / span : top == g ? 2.0f + (b - r) / span : 4.0f + (r - g) / span;
        hue = (hue < 0.0f ? hue + 6.0f : hue) * 2.0f; // 0..12
        const int low = static_cast<int>(hue);
        shares[low % 12] += 1.0f - (hue - low);
        shares[(low + 1) % 12] += hue - low;
    }
    for (float& share : shares) share /= static_cast<float>(std::max<std::size_t>(1, count));
    return shares;
}

inline float Common(const Shares& a, const Shares& b) {
    float sum = 0.0f;
    for (std::size_t i = 0; i < a.size(); ++i) sum += std::min(a[i], b[i]);
    return sum;
}

// Less its mean, over its spread: two of them multiplied say how alike they are (1: the same).
inline void Level(std::vector<float>& values) {
    double sum = 0.0, squares = 0.0;
    for (const float v : values) sum += v, squares += static_cast<double>(v) * v;
    const double mean = sum / values.size(), spread = std::sqrt(std::max(0.0, squares / values.size() - mean * mean)) + 1e-3;
    for (float& v : values) v = static_cast<float>((v - mean) / spread);
}
inline float Alike(const std::vector<float>& a, const std::vector<float>& b) {
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += static_cast<double>(a[i]) * b[i];
    return static_cast<float>(sum / std::max<std::size_t>(1, a.size()));
}

inline std::vector<float> Greys(const Small& picture, int left, int top, int width, int height) {
    std::vector<float> out;
    out.reserve(static_cast<std::size_t>(width) * height);
    for (int y = top; y < top + height; ++y)
        for (int x = left; x < left + width; ++x) {
            const float* p = picture.at(x, y);
            out.push_back(0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]);
        }
    return out;
}

inline constexpr int kWide = 92, kHigh = 43;       // a banner's small copy
inline constexpr std::array<int, 4> kSides{26, 32, 38, 43}; // the icon's in it

struct Icon {
    Shares colours{};
    std::array<std::vector<float>, 4> drawing;
};

inline Icon LookAtIcon(const unsigned char* rgba, int width, int height) {
    Icon icon;
    icon.colours = Colours(Resize(rgba, width, height, 64, 64));
    for (std::size_t i = 0; i < kSides.size(); ++i) {
        icon.drawing[i] = Greys(Resize(rgba, width, height, kSides[i], kSides[i]), 0, 0, kSides[i], kSides[i]);
        Level(icon.drawing[i]);
    }
    return icon;
}

// A strip of one colour down its left edge that ends there (a box's, with the console's name), or a red logo in an upper corner.
inline bool ConsoleMark(const Small& p) { // 460x215
    const auto near = [](const float* a, const float* b, float by) {
        return std::abs(a[0] - b[0]) < by && std::abs(a[1] - b[1]) < by && std::abs(a[2] - b[2]) < by;
    };
    for (const int edge : {12, 17, 22, 27, 32}) {
        std::map<int, std::pair<int, std::array<double, 3>>> shades;
        int count = 0;
        for (int y = 4; y < p.height - 4; ++y)
            for (int x = 2; x < edge; ++x, ++count) {
                const float* c = p.at(x, y);
                auto& shade = shades[static_cast<int>(c[0] / 24) * 400 + static_cast<int>(c[1] / 24) * 20 + static_cast<int>(c[2] / 24)];
                ++shade.first;
                for (int i = 0; i < 3; ++i) shade.second[i] += c[i];
            }
        const auto most = std::max_element(shades.begin(), shades.end(), [](const auto& a, const auto& b) { return a.second.first < b.second.first; });
        float ground[3];
        for (int i = 0; i < 3; ++i) ground[i] = static_cast<float>(most->second.second[i] / most->second.first);
        int flat = 0, beyond = 0, beside = 0;
        for (int y = 4; y < p.height - 4; ++y) {
            for (int x = 2; x < edge; ++x) flat += near(p.at(x, y), ground, 26.0f);
            for (int x = edge + 3; x < edge + 12; ++x, ++beside) beyond += near(p.at(x, y), ground, 34.0f);
        }
        if (flat * 100 > count * 60 && beyond * 100 < beside * 25) return true;
    }
    const auto red = [&](int left, int right, int bottom) {
        int hits = 0, all = 0;
        for (int y = 2; y < bottom; ++y)
            for (int x = left; x < right; ++x, ++all) {
                const float* c = p.at(x, y);
                hits += c[0] > 165.0f && c[1] < 75.0f && c[2] < 80.0f;
            }
        return hits * 2 > all;
    };
    return red(2, 40, 35) || red(p.width - 66, p.width - 8, 30);
}

// Which of the first ones the player is asked about: worth almost the same, and not one picture twice (cut another way, or
// with a label: its colours are the same then: 0.85 and more, those of two pictures 0.74 at most in 17 games). `ranked`: worth and place, best first. At most kAsked; one alone is no question, so then none.
inline constexpr float kTie = 0.08f, kSamePicture = 0.80f, kSameColours = 0.80f;
inline constexpr std::size_t kAsked = 4;
template <typename Pictures>
std::vector<int> Tied(const std::vector<std::pair<float, int>>& ranked, const Pictures& pictures) {
    std::vector<int> tied;
    for (const auto& [value, i] : ranked) {
        if (value < ranked.front().first - kTie || tied.size() == kAsked) break;
        if (std::none_of(tied.begin(), tied.end(), [&](int k) { return Alike(pictures[i].small, pictures[k].small) > kSamePicture || Common(pictures[i].tones, pictures[k].tones) > kSameColours; })) tied.push_back(i);
    }
    if (tied.size() < 2) tied.clear();
    return tied;
}

struct Banner {
    bool known = false; // its small copy was there
    bool marked = false;
    float colours = 0.0f, layout = 0.0f;
    Shares tones;
    std::vector<float> small;
};

inline Banner LookAtBanner(const Icon& icon, const unsigned char* rgba, int width, int height) {
    Banner banner;
    if (!rgba || width < 60 || height < 30) return banner;
    banner.known = true;
    banner.marked = ConsoleMark(Resize(rgba, width, height, 460, 215));
    banner.tones = Colours(Resize(rgba, width, height, 64, 64));
    banner.colours = Common(icon.colours, banner.tones);
    Small small = Resize(rgba, width, height, kWide, kHigh);
    banner.layout = -1.0f;
    for (std::size_t i = 0; i < kSides.size(); ++i)
        for (int y = 0; y + kSides[i] <= kHigh; y += 3)
            for (int x = 0; x + kSides[i] <= kWide; x += 2) {
                std::vector<float> part = Greys(small, x, y, kSides[i], kSides[i]);
                Level(part);
                banner.layout = std::max(banner.layout, Alike(icon.drawing[i], part));
            }
    banner.small = std::move(small.rgb);
    Level(banner.small);
    return banner;
}

// The banners' places in the list, best first. `scores`: BackgroundArt::ScoreCandidate's; one far below the best (another
// language, a style that does not fit), without a small copy or with a console's mark keeps its place behind the others.
inline std::vector<int> Order(const std::vector<Banner>& banners, const std::vector<int>& scores, std::vector<int>* tied = nullptr) {
    std::vector<int> good, rest;
    const int best_score = scores.empty() ? 0 : *std::max_element(scores.begin(), scores.end());
    for (int i = 0; i < static_cast<int>(scores.size()); ++i)
        (i < static_cast<int>(banners.size()) && banners[i].known && !banners[i].marked && scores[i] > best_score - 25 ? good : rest).push_back(i);
    if (good.empty()) return rest;
    const auto value = [&](int i) { return static_cast<float>(scores[i]) + 30.0f * banners[i].colours + 15.0f * banners[i].layout; };
    std::stable_sort(good.begin(), good.end(), [&](int a, int b) { return value(a) > value(b); });
    const float least = banners[good.front()].colours - 0.10f;
    std::vector<std::pair<float, int>> near;
    std::vector<int> order;
    for (const int i : good) {
        if (banners[i].colours < least) continue;
        std::vector<float> alike;
        for (const int k : good)
            if (k != i && banners[k].colours >= least) alike.push_back(Alike(banners[i].small, banners[k].small));
        std::sort(alike.rbegin(), alike.rend());
        alike.resize(std::min<std::size_t>(alike.size(), 6));
        float company = 0.0f;
        for (const float a : alike) company += a / static_cast<float>(alike.size());
        near.emplace_back(company + banners[i].colours + 0.5f * banners[i].layout, i);
    }
    std::stable_sort(near.begin(), near.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    // Hardly a difference between the first ones: the site's own order decides (a copy with a small label added, an add-on's
    // or a mod's name, is as like as the plain one, and mostly came later).
    const auto close = std::find_if(near.begin(), near.end(), [&](const auto& n) { return n.first < near.front().first - kClose; });
    if (tied) *tied = Tied(near, banners);
    std::stable_sort(near.begin(), close, [](const auto& a, const auto& b) { return a.second < b.second; });
    for (const auto& [_, i] : near) order.push_back(i);
    for (const int i : good)
        if (banners[i].colours < least) order.push_back(i);
    order.insert(order.end(), rest.begin(), rest.end());
    return order;
}

} // namespace Eden::ArtRank
