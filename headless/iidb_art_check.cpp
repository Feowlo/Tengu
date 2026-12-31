// SPDX-License-Identifier: GPL-3.0-or-later
// iiDB's part of a game's art (iidb_art.h) on a PC: its list read, what of it may go behind Home, which banners are
// pictures, and a card made of a banner and a logo.
#undef NDEBUG
#include "iidb_art.h"

#include <cassert>
#include <cstdio>
#include <random>

using namespace Eden::IiDb;

namespace {
template <class Colour>
Image Paint(int width, int height, Colour colour) {
    Image out{width, height, {}};
    out.rgba.reserve(static_cast<std::size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (const int value : colour(x, y)) out.rgba.push_back(static_cast<std::uint8_t>(std::clamp(value, 0, 255)));
    return out;
}
using Rgba = std::array<int, 4>;
// Patches of many colours, as a drawing has them; quiet from `calm` on.
Image Scene(int seed, int calm = 1 << 20) {
    std::mt19937 random(static_cast<unsigned>(seed));
    std::vector<Rgba> patches;
    for (int i = 0; i < 64 * 36; ++i) patches.push_back({static_cast<int>(random() % 256), static_cast<int>(random() % 256), static_cast<int>(random() % 256), 255});
    return Paint(1280, 720, [&](int x, int y) { return x >= calm ? Rgba{90, 120, 160, 255} : patches[static_cast<std::size_t>(y / 20 * 64 + x / 20)]; });
}
bool Real(const Image& picture) { return LooksReal(picture.rgba.data(), picture.width, picture.height); }

void Lists() {
    const char* answer = R"({"success":true,"data":[{"id":7,"name":"Paint Arena 3","year":null,
        "banners":[{"url":"https://assets.iisu.network/games/7/banner/a_1-B.png","width":3840,"height":2160,"bytes":6339628},
                   {"url":"https://assets.iisu.network/games/8/banner/other.png"},
                   {"url":"https://assets.iisu.network/games/7/logo/l.png"},
                   {"url":"https://assets.iisu.network/games/7/banner/../../x.png"},
                   {"url":"https://assets.iisu.network.elsewhere.example/games/7/banner/b.png"},
                   {"url":"http://assets.iisu.network/games/7/banner/c.png"}, 5],
        "logos":[{"url":"https://assets.iisu.network/games/7/logo/l.png","width":null}],"boxart":null,"icons":[]}]})";
    const auto game = ReadGame(answer, "Paint Arena\xE2\x84\xA2 3 - Nintendo Switch 2 Edition", 0x0100C2500FC20000ull);
    assert(game && game->id == 7 && game->banners.size() == 1 && game->banners[0].width == 3840 && game->banners[0].bytes == 6339628);
    assert(game->logos.size() == 1 && game->logos[0].width == 0 && game->boxart.empty());
    // Never a guess, and nothing of an answer that is none.
    assert(!ReadGame(answer, "Paint Arena", 1) && !ReadGame(answer, "Paint Arena 2", 1));
    for (const char* none : {"", "[]", R"({"success":true,"data":[]})", R"({"success":false,"data":[{"id":7,"name":"x"}]})", R"({"success":true,"data":[3,{"id":"7"}]})"})
        assert(!ReadGame(none, "x", 1));
    assert(Loads({"", 3840, 2160, 10u << 20}) && !Loads({"", 7680, 4320, 0}) && !Loads({"", 0, 0, 17u << 20}));
    assert(IsLink(game->banners[0].url) && !IsLink("https://cdn2.steamgriddb.com/hero/a.png") && !IsLink(""));
}

void Looks() {
    assert(Real(Scene(1)) && Real(Scene(2, 640))); // half of it empty sky
    assert(!Real(Paint(1920, 1080, [](int x, int y) { return Rgba{(x + y) / 60 % 2 ? 222 : 214, 44, 36, 255}; })));           // a red sheet, faint stripes
    assert(!Real(Paint(1920, 1080, [](int, int y) { return Rgba{10, 40 + y / 9, 110 + y / 9, 255}; })));                       // a blue gradient
    assert(!Real(Paint(1920, 1080, [](int x, int y) { return x / 200 % 2 && y / 200 % 2 ? Rgba{244, 244, 244, 255} : Rgba{253, 254, 252, 255}; }))); // pale shapes
    assert(!Real(Paint(1920, 1080, [](int x, int y) { return y < 250 + x % 300 / 3 ? Rgba{255, 255, 255, 255} : Rgba{0, 110, 200 - x / 20, 255}; }))); // a silhouette
    assert(!Real(Image{}));
}

// What may go behind Home: banners first, only what loads, at most 24 with up to 6 heroes among them, with small copies.
void Behind() {
    const std::string hash(64, 'a'), small = "https://assets.iisu.network/thumbnail/";
    assert(IsSmall(small + "3932/" + hash + ".webp"));
    for (const std::string& no : {small + "3932/" + hash + ".png", small + "3932/" + hash.substr(1) + ".webp", small + "x/" + hash + ".webp",
                                  small + "/" + hash + ".webp", small + "12345678901/" + hash + ".webp", small + "1/" + hash.substr(1) + "G.webp",
                                  "https://elsewhere.example/thumbnail/1/" + hash + ".webp", std::string{}, small + ".webp"})
        assert(!IsSmall(no));
    const auto list = [&](int banners, int heroes) {
        const auto some = [&](const char* slot, int count) {
            std::string text;
            for (int i = 0; i < count; ++i)
                text += std::string(i ? "," : "") + R"({"url":"https://assets.iisu.network/games/7/)" + slot + "/p" + std::to_string(i) +
                        R"(.png","width":1920,"height":1080,"likes":)" + std::to_string(i) + R"(,"small":")" + small + std::to_string(i + 1) + "/" +
                        (i == 1 ? "../x" : hash) + ".webp\"}";
            return text;
        };
        const auto game = ReadGame(R"({"success":true,"data":[{"id":7,"name":"x","banners":[)" + some("banner", banners) + R"(],"heroes":[)" + some("hero", heroes) + "]}]}", "x", 1);
        assert(game && static_cast<int>(game->heroes.size()) == heroes);
        return Backgrounds(*game);
    };
    const auto banners = [](const std::vector<Eden::BackgroundArt::Candidate>& all) {
        return std::count_if(all.begin(), all.end(), [](const auto& one) { return IsBanner(one.url); });
    };
    auto all = list(3, 2);
    assert(all.size() == 5 && banners(all) == 3 && IsBanner(all[2].url) && !IsBanner(all[3].url));
    assert(all[2].votes == 2 && IsSmall(all[2].small) && all[1].small.empty());
    all = list(40, 9);
    assert(all.size() == 24 && banners(all) == 18);
    all = list(2, 40);
    assert(all.size() == 24 && banners(all) == 2);
    assert(list(30, 0).size() == 24 && list(0, 0).empty());
    Game large;
    large.banners = {{"https://assets.iisu.network/games/7/banner/a.png", 7680, 4320, 0, {}, 0}};
    assert(Backgrounds(large).empty());

    // SteamGridDB's part given anew: the order and iiDB's stay.
    const auto named = [](const char* url) {
        Eden::BackgroundArt::Candidate one;
        one.url = url;
        return one;
    };
    const auto after = Others({named("a"), named("https://assets.iisu.network/games/7/banner/b.png"), named("c"), named("d")}, {named("e"), named("d"), named("a")});
    assert(after.size() == 4 && after[0].url == "a" && IsBanner(after[1].url) && after[2].url == "d" && after[3].url == "e");
}

void Cards() {
    // A white logo with empty space round it, 600x200 of it drawn (with holes).
    const Image drawn = Paint(1000, 500, [](int x, int y) {
        const bool in = x >= 200 && x < 800 && y >= 150 && y < 350 && (x / 25 + y / 25) % 2 == 0;
        return Rgba{255, 255, 255, in ? 255 : 0};
    });
    const Image logo = TrimLogo(drawn);
    assert(logo.width == 600 && logo.height == 200);
    assert(TrimLogo(Paint(400, 200, [](int, int) { return Rgba{255, 255, 255, 255}; })).empty());                       // a ground of its own
    assert(TrimLogo(Paint(400, 200, [](int x, int) { return Rgba{5, 5, 5, x % 40 < 20 ? 255 : 0}; })).empty());         // black
    assert(TrimLogo(Paint(400, 200, [](int, int) { return Rgba{0, 0, 0, 0}; })).empty() && TrimLogo(Image{}).empty()); // nothing

    // Any shape: within its bounds, never stretched, away from the edges.
    const Image busy_left = Scene(4, 640);
    for (const double shape : {0.5, 1.0, 1.5, 3.0, 8.0}) {
        const Box box = PlaceLogo(busy_left, shape);
        assert(box.width > 0 && box.width <= 1280 * 0.42 + 1 && box.height <= 720 * 0.46 + 1);
        assert(std::abs(static_cast<double>(box.width) / box.height / shape - 1.0) < 0.03);
        assert(box.x >= 1280 * 0.05 - 1 && box.x + box.width <= 1280 * 0.95 + 1 && box.y + box.height <= 720 * 0.93 + 1);
        assert(box.x >= 640); // where it is calm
    }
    Image card = busy_left;
    const Box box = MakeCard(card, logo);
    const auto at = [](const Image& picture, int x, int y) { return picture.rgba.data() + (static_cast<std::size_t>(y) * picture.width + x) * 4; };
    int white = 0, darker = 0;
    for (int y = box.y; y < box.y + box.height; ++y)
        for (int x = box.x; x < box.x + box.width; ++x) {
            white += at(card, x, y)[0] > 240;
            darker += at(card, x, y)[2] < at(busy_left, x, y)[2] - 40;
        }
    assert(white * 100 > box.width * box.height * 35 && darker * 100 > box.width * box.height * 35);
    assert(std::equal(at(card, 0, 0), at(card, 300, 0), at(busy_left, 0, 0))); // far from it nothing changed
    assert(MakeCard(card, Image{}).width == 0);
}

// What is kept: a card of SteamGridDB's before a made one, and iiDB asked once per game and interval.
void Files() {
    namespace Art = Eden::BackgroundArt;
    const std::string covers = (std::filesystem::temp_directory_path() / "iidb-art-check").string();
    std::filesystem::remove_all(covers);
    std::filesystem::create_directories(Art::Folder(covers));
    const auto put = [](const std::string& path) { std::fclose(std::fopen(path.c_str(), "wb")); };
    const std::uint64_t id = 0x0100C2500FC20000ull;
    const std::time_t now = std::time(nullptr);
    for (const Art::Kind kind : {Art::kCard, Art::kBackground, Art::kSquare}) put(Art::DownloadPath(covers, id, kind, Art::kIiDb));
    assert(Art::KeptCard(covers, id) == Art::CardPath(covers, id, Art::kIiDb) && Art::KeptArt(covers, id) == Art::ArtPath(covers, id, Art::kIiDb));
    assert(Art::KeptSquare(covers, id) == Art::SquarePath(covers, id, Art::kIiDb));
    put(Art::CardPath(covers, id, Art::kSteamGridDb));
    assert(Art::KeptCard(covers, id) == Art::CardPath(covers, id, Art::kSteamGridDb));
    const std::string note = Art::IiDbNotePath(covers, id);
    assert(!Art::RecentMiss(note, Art::kIiDb, now) && Art::WriteMiss(note, Art::kIiDb, now) && Art::RecentMiss(note, Art::kIiDb, now));
    assert(!Art::RecentMiss(Art::MissPath(covers, id, Art::kBackground), Art::kSteamGridDb, now));
    Art::ArtPick pick;
    pick.tied = {"a", "b"};
    put(Art::AskPath(covers, id, Art::kCard, 1));
    Art::ForgetAsked(covers, id, Art::kCard, pick);
    assert(pick.tied.empty() && !Art::Exists(Art::AskPath(covers, id, Art::kCard, 1)));
    (void)Art::PurgeOthers(covers, {}, {});
    assert(!Art::Exists(note) && Art::KeptCard(covers, id).empty() && Art::KeptSquare(covers, id).empty());
    std::filesystem::remove_all(covers);
}
} // namespace

int main() {
    Lists();
    Looks();
    Behind();
    Cards();
    Files();
    std::puts("iidb art: ok");
    return 0;
}
