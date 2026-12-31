// SPDX-License-Identifier: GPL-3.0-or-later
// iiDB (https://iidb.iisu.network), the second source of a game's art (background_art.h). Only the project's art server
// asks it (art_server.h IiDbUrl); the pictures come from its CDN, with no key and no signature.
//
//   background  its banners (16:9, no logo) and heroes, weighed together with SteamGridDB's heroes (art_agree.h);
//   square      its first box art;
//   card        made of a banner and its logo (MakeCard), only while SteamGridDB has none: the background's, when that
//               is a banner.
//
// What can be decided without a console or a network: iidb_art_check.cpp runs it on a PC.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "art_agree.h"
#include "art_rank.h"
#include "background_art.h"
#include "pe/gfx/image.hpp"

namespace Eden::IiDb {

using pe::gfx::Image;

// ---- its list ----

inline constexpr std::string_view kCdn = "https://assets.iisu.network/games/";
inline constexpr std::string_view kSmallCdn = "https://assets.iisu.network/thumbnail/"; // <number>/<64 hex digits>.webp
inline constexpr int kLargestSide = 4096; // what eden_decode_picture reads

struct Shot {
    std::string url;
    int width = 0, height = 0; // 0: not said
    std::uint64_t bytes = 0;
    std::string small; // the address of its small copy, "" without one
    int likes = 0;
};
struct Game {
    std::uint64_t id = 0;
    std::string name;
    std::vector<Shot> banners, heroes, logos, boxart;
};

// Whether a picture's address is one of iiDB's; with `slot` ("banner"), one of that game's of that kind.
inline bool IsLink(std::string_view url, std::uint64_t game = 0, std::string_view slot = {}) {
    if (!url.starts_with(kCdn)) return false;
    if (slot.empty()) return true;
    const std::string folder = std::string{kCdn} + std::to_string(game) + "/" + std::string(slot) + "/";
    if (!url.starts_with(folder) || url.size() == folder.size()) return false;
    return std::all_of(url.begin() + static_cast<std::ptrdiff_t>(folder.size()), url.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '_' || c == '-' || c == '.';
    });
}

inline bool IsBanner(std::string_view url) { return IsLink(url) && url.find("/banner/") != url.npos; }

// Whether an address is that of a small copy.
inline bool IsSmall(std::string_view url) {
    if (!url.starts_with(kSmallCdn) || !url.ends_with(".webp")) return false;
    url = url.substr(kSmallCdn.size(), url.size() - kSmallCdn.size() - 5);
    const std::size_t slash = url.find('/');
    if (slash == 0 || slash > 10 || url.size() != slash + 65) return false;
    return std::all_of(url.begin(), url.begin() + static_cast<std::ptrdiff_t>(slash), [](char c) { return c >= '0' && c <= '9'; }) &&
           std::all_of(url.begin() + static_cast<std::ptrdiff_t>(slash) + 1, url.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// The game `name` in the art server's answer, by the rules of SteamGridDB's games (MatchGame: never a guess).
inline std::optional<Game> ReadGame(std::string_view answer, std::string_view name, std::uint64_t title_id) {
    const auto document = nlohmann::json::parse(answer, nullptr, false);
    if (document.is_discarded() || !document.is_object()) return std::nullopt;
    const auto success = document.find("success"), data = document.find("data");
    if (success == document.end() || *success != true || data == document.end() || !data->is_array()) return std::nullopt;
    const auto number = [](const nlohmann::json& item, const char* key) -> std::uint64_t {
        const auto it = item.find(key);
        return it != item.end() && it->is_number_unsigned() ? it->get<std::uint64_t>() : 0;
    };
    const auto text = [](const nlohmann::json& item, const char* key) {
        const auto it = item.find(key);
        return it != item.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    std::vector<BackgroundArt::FoundGame> found;
    for (const auto& item : *data)
        if (item.is_object() && number(item, "id") != 0)
            found.push_back({number(item, "id"), text(item, "name"), false, static_cast<int>(std::min<std::uint64_t>(number(item, "year"), 9999))});
    const BackgroundArt::GameMatch match = BackgroundArt::MatchGame(found, name, 0, BackgroundArt::ConsoleYear(title_id));
    if (match.id == 0) return std::nullopt;
    Game game{match.id, match.name, {}, {}, {}, {}};
    for (const auto& item : *data) {
        if (!item.is_object() || number(item, "id") != match.id) continue;
        const auto shots = [&](const char* list, const char* slot, std::vector<Shot>& to) {
            const auto all = item.find(list);
            if (all == item.end() || !all->is_array()) return;
            for (const auto& one : *all) {
                if (!one.is_object()) continue;
                Shot shot{text(one, "url"), static_cast<int>(std::min<std::uint64_t>(number(one, "width"), 1u << 20)),
                          static_cast<int>(std::min<std::uint64_t>(number(one, "height"), 1u << 20)), number(one, "bytes"),
                          text(one, "small"), static_cast<int>(std::min<std::uint64_t>(number(one, "likes"), 1u << 20))};
                if (!IsSmall(shot.small)) shot.small.clear();
                if (IsLink(shot.url, match.id, slot)) to.push_back(std::move(shot));
            }
        };
        shots("banners", "banner", game.banners);
        shots("heroes", "hero", game.heroes);
        shots("logos", "logo", game.logos);
        shots("boxart", "boxart", game.boxart);
        break;
    }
    return game;
}

// Whether a picture is worth its download: not larger than what is taken or read.
inline bool Loads(const Shot& shot) {
    return shot.bytes <= BackgroundArt::kMaxDownload && shot.width <= kLargestSide && shot.height <= kLargestSide;
}

// What may go behind Home, the banners first: as many as are looked at (ArtAgree::kLooked).
inline std::vector<BackgroundArt::Candidate> Backgrounds(const Game& game) {
    std::vector<BackgroundArt::Candidate> banners, heroes;
    const auto take = [](const std::vector<Shot>& from, const char* style, std::vector<BackgroundArt::Candidate>& to) {
        for (const Shot& shot : from)
            if (Loads(shot)) to.push_back({shot.url, style, {}, shot.width, shot.height, shot.likes, 0, {}, shot.small});
    };
    take(game.banners, "iiDB banner", banners);
    take(game.heroes, "iiDB hero", heroes);
    constexpr std::size_t kMost = ArtAgree::kLooked, kHeroes = ArtAgree::kLookedHeroes;
    heroes.resize(std::min(heroes.size(), std::max(kHeroes, kMost - std::min(kMost, banners.size()))));
    banners.resize(std::min(banners.size(), kMost - std::min(kMost, heroes.size())));
    banners.insert(banners.end(), heroes.begin(), heroes.end());
    return banners;
}

// The list to go on with after SteamGridDB's part of `now` was given anew: the order stays, with iiDB's in it; what is new
// comes last.
inline std::vector<BackgroundArt::Candidate> Others(const std::vector<BackgroundArt::Candidate>& now, std::vector<BackgroundArt::Candidate> given) {
    const auto in = [](const std::vector<BackgroundArt::Candidate>& list, const std::string& url) {
        return std::any_of(list.begin(), list.end(), [&](const BackgroundArt::Candidate& one) { return one.url == url; });
    };
    std::vector<BackgroundArt::Candidate> out;
    for (const BackgroundArt::Candidate& one : now)
        if (IsLink(one.url) || in(given, one.url)) out.push_back(one);
    for (BackgroundArt::Candidate& one : given)
        if (!in(now, one.url)) out.push_back(std::move(one));
    return out;
}

// ---- which banner, where the small copies do not tell ----

// Whether there is something to see: no plain colour, gradient, faint pattern or silhouette. In a small copy, how many
// places differ from the one beside or below them: 58 % and more in 8 real banners, 8 % and less in 4 of the others.
inline bool LooksReal(const unsigned char* rgba, int width, int height) {
    return rgba && width >= 96 && height >= 54 && ArtRank::Detail(rgba, width, height, 10.0f) >= 0.20f;
}
inline constexpr std::size_t kLooks = 4; // banners looked at one after another, at most: one may have 10 MB

// ---- a card made of a banner and a logo ----

inline constexpr int kCardWidth = 1920; // a made card's at most

// The logo without the empty space round it; empty when it is none that can be read on the shadow: a picture with a
// ground of its own, almost black, or tiny.
inline Image TrimLogo(const Image& logo) {
    int left = logo.width, top = logo.height, right = 0, bottom = 0;
    const auto at = [&](int x, int y) { return logo.rgba.data() + (static_cast<std::size_t>(y) * logo.width + x) * 4; };
    for (int y = 0; y < logo.height; ++y)
        for (int x = 0; x < logo.width; ++x)
            if (at(x, y)[3] > 16) left = std::min(left, x), right = std::max(right, x + 1), top = std::min(top, y), bottom = std::max(bottom, y + 1);
    Image out;
    if (right - left < 96 || bottom - top < 24) return out;
    double solid = 0.0, light = 0.0;
    for (int y = top; y < bottom; ++y)
        for (int x = left; x < right; ++x) {
            const std::uint8_t* p = at(x, y);
            solid += p[3];
            light += (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) * p[3];
        }
    if (solid > 0.97 * 255.0 * (right - left) * (bottom - top) || light < 48.0 * solid) return out;
    out.width = right - left;
    out.height = bottom - top;
    out.rgba.reserve(static_cast<std::size_t>(out.width) * out.height * 4);
    for (int y = top; y < bottom; ++y) out.rgba.insert(out.rgba.end(), at(left, y), at(left, y) + static_cast<std::size_t>(out.width) * 4);
    return out;
}

struct Box {
    int x = 0, y = 0, width = 0, height = 0;
};

// Where a logo of that shape (width / height) goes: at most 42 % of the width and 46 % of the height, 5 % from the
// sides and 7 % from the bottom; left, right or in the middle, low or centred, where the picture is calmest.
inline Box PlaceLogo(const Image& card, double shape) {
    if (card.empty() || shape <= 0.0) return {};
    // Measured in a copy of 920 across, slightly blurred.
    constexpr int kWide = 920;
    const int high = std::max(16, static_cast<int>(static_cast<long long>(kWide) * card.height / card.width));
    std::vector<float> grey = ArtRank::Greys(ArtRank::Resize(card.rgba.data(), card.width, card.height, kWide, high), 0, 0, kWide, high);
    for (const int step : {1, kWide, 1, kWide}) { // the mean of five, twice each way
        const std::vector<float> from = grey;
        const int across = step == 1 ? kWide : high;
        for (int i = 0; i < static_cast<int>(grey.size()); ++i) {
            const int place = step == 1 ? i % kWide : i / kWide;
            float sum = 0.0f;
            for (int k = -2; k <= 2; ++k) sum += from[static_cast<std::size_t>(i + (std::clamp(place + k, 0, across - 1) - place) * step)];
            grey[static_cast<std::size_t>(i)] = sum / 5.0f;
        }
    }
    double w = kWide * 0.42, h = w / shape;
    if (h > high * 0.46) h = high * 0.46, w = h * shape;
    const auto unrest = [&](double x, double y) {
        double sum = 0.0;
        int count = 0;
        for (int v = static_cast<int>(y); v < static_cast<int>(y + h) && v + 1 < high; ++v)
            for (int u = static_cast<int>(x); u < static_cast<int>(x + w) && u + 1 < kWide; ++u, ++count) {
                const std::size_t i = static_cast<std::size_t>(v) * kWide + static_cast<std::size_t>(u);
                sum += std::abs(grey[i + 1] - grey[i]) + std::abs(grey[i + kWide] - grey[i]);
            }
        return sum / std::max(1, count);
    };
    double best = 0.0, best_x = -1.0, best_y = 0.0;
    const double left = kWide * 0.05, right = kWide * 0.95 - w, middle = (kWide - w) / 2.0;
    const double low = high * 0.93 - h, centred = (high - h) / 2.0;
    for (const double x : {left, right, middle})
        for (const double y : {low, centred})
            if (const double value = unrest(x, y) * (x == middle ? 1.25 : 1.0) * (y == centred ? 1.08 : 1.0); best_x < 0.0 || value < best)
                best = value, best_x = x, best_y = y;
    const double scale = static_cast<double>(card.width) / kWide;
    return {static_cast<int>(best_x * scale), static_cast<int>(best_y * scale), std::max(1, static_cast<int>(w * scale)),
            std::max(1, static_cast<int>(h * scale))};
}

// `logo` (TrimLogo) drawn on `card`, a soft dark shadow behind it. Where it stands; nothing (0 wide): not drawn.
inline Box MakeCard(Image& card, const Image& logo) {
    if (card.empty() || logo.empty()) return {};
    const Box box = PlaceLogo(card, static_cast<double>(logo.width) / logo.height);
    const auto on = [&](int x, int y) { return card.rgba.data() + (static_cast<std::size_t>(y) * card.width + x) * 4; };
    // The shadow: an ellipse wider than the logo by a quarter each side, its edge melting away.
    const double across = box.width * 0.75, down = box.height * 0.85, centre_x = box.x + box.width / 2.0, centre_y = box.y + box.height / 2.0;
    const double soft = std::min(0.9, 180.0 * card.width / 920.0 / (across + down));
    for (int y = 0; y < card.height; ++y)
        for (int x = 0; x < card.width; ++x) {
            const double away = std::hypot((x + 0.5 - centre_x) / across, (y + 0.5 - centre_y) / down);
            if (away >= 1.0 + soft) continue;
            const double part = std::clamp((1.0 + soft - away) / (2.0 * soft), 0.0, 1.0);
            const double light = 1.0 - 0.59 * part * part * (3.0 - 2.0 * part);
            for (int i = 0; i < 3; ++i) on(x, y)[i] = static_cast<std::uint8_t>(on(x, y)[i] * light + 0.5);
        }
    // The logo: each pixel the mean of what lies under it, read smoothly; its colours count as much as they cover.
    const double step = static_cast<double>(logo.width) / box.width, step_down = static_cast<double>(logo.height) / box.height;
    const int looks = std::clamp(static_cast<int>(std::ceil(std::max(step, step_down))), 1, 8);
    for (int y = std::max(0, box.y); y < std::min(card.height, box.y + box.height); ++y)
        for (int x = std::max(0, box.x); x < std::min(card.width, box.x + box.width); ++x) {
            double colour[3]{}, cover = 0.0;
            for (int v = 0; v < looks; ++v)
                for (int u = 0; u < looks; ++u) {
                    const double from_x = std::clamp((x - box.x + (u + 0.5) / looks) * step - 0.5, 0.0, logo.width - 1.0);
                    const double from_y = std::clamp((y - box.y + (v + 0.5) / looks) * step_down - 0.5, 0.0, logo.height - 1.0);
                    const int x0 = static_cast<int>(from_x), y0 = static_cast<int>(from_y);
                    for (int k = 0; k < 4; ++k) {
                        const int px = std::min(x0 + (k & 1), logo.width - 1), py = std::min(y0 + (k >> 1), logo.height - 1);
                        const double share = (k & 1 ? from_x - x0 : 1.0 - from_x + x0) * (k >> 1 ? from_y - y0 : 1.0 - from_y + y0);
                        const std::uint8_t* p = logo.rgba.data() + (static_cast<std::size_t>(py) * logo.width + px) * 4;
                        const double weight = share * p[3] / 255.0;
                        cover += weight;
                        for (int i = 0; i < 3; ++i) colour[i] += weight * p[i];
                    }
                }
            const double all = static_cast<double>(looks) * looks;
            for (int i = 0; i < 3; ++i)
                on(x, y)[i] = static_cast<std::uint8_t>(std::clamp(on(x, y)[i] * (1.0 - cover / all) + colour[i] / all + 0.5, 0.0, 255.0));
        }
    return box;
}

} // namespace Eden::IiDb
