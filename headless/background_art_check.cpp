// SPDX-License-Identifier: GPL-3.0-or-later
// A game's art for Home (background_art.h) on a PC: the pictures read from SteamGridDB's answers (as they answered in December 2026), the names searched, the files kept,
// their trimming, and their removal with a game that left the library.
#undef NDEBUG
#include "background_art.h"
#include "art_rank.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace Eden::BackgroundArt;

namespace {
void Put(const std::string& path, std::size_t bytes) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    assert(file);
    const std::string data(bytes, 'x');
    assert(std::fwrite(data.data(), 1, data.size(), file) == data.size());
    std::fclose(file);
}
void Age(const std::string& path, std::time_t at) {
    const struct utimbuf times{at, at};
    assert(::utime(path.c_str(), &times) == 0);
}
} // namespace

int main() {
    // ---- SteamGridDB ----
    assert(SearchName("Kart Carnival\xE2\x84\xA2 8 Deluxe") == "Kart Carnival 8 Deluxe");
    assert(SearchName(" Caf\xC3\xA9s\xC2\xAE Nocturne ") == "Caf\xC3\xA9s Nocturne");
    // The game: its name normalized; one clear game, or the closest to choose from, never a guess.
    assert(NormalName("Kart Carnival\xE2\x84\xA2 8 Deluxe") == "kart carnival 8 deluxe");
    assert(NormalName("Iron Crown: Weaver's Fortune ") == "iron crown weavers fortune");
    assert(NormalName("Super Harbor Bros. Wonder - Nintendo Switch 2 Edition") == "super harbor bros wonder");
    assert(NormalName("The Legend of Arden: Song of the Hills \xE2\x80\x93 Nintendo Switch 2 Edition") ==
           "the legend of arden song of the hills");
    assert(NormalName("Caf\xC3\xA9s\xC2\xAE Nocturne") == "caf\xC3\xA9s nocturne");
    const auto found = SteamGridDbGames(R"({"success":true,"data":[
        {"id":5254,"name":"Kart Carnival 8 Deluxe","verified":true,"release_date":1493337600},
        {"id":17,"name":"Kart Carnival 8","verified":true},
        {"id":99,"name":"Kart Carnival 8 Deluxe","verified":false}]})");
    assert(found.size() == 3 && found[0].year == 2017 && found[0].verified && !found[2].verified);
    GameMatch match = MatchGame(found, "Kart Carnival\xE2\x84\xA2 8 Deluxe");
    assert(match.id == 5254 && match.choices.empty()); // two of this name, one verified
    match = MatchGame(SteamGridDbGames(R"({"success":true,"data":[{"id":1,"name":"Tetris"},{"id":2,"name":"TETRIS!"}]})"), "Tetris");
    assert(match.id == 0 && match.choices.size() == 2); // two of this name, neither verified: asked
    match = MatchGame(SteamGridDbGames(R"({"success":true,"data":[{"id":7,"name":"Paint Arena 3: Expansion Pass"},
        {"id":8,"name":"Paint Arena 3"}]})"), "Paint Arena 3");
    assert(match.id == 8);
    match = MatchGame(SteamGridDbGames(R"({"success":true,"data":[{"id":7,"name":"Nocturne Deluxe"},{"id":9,"name":"Other"}]})"),
                      "Nocturne");
    assert(match.id == 0 && match.choices.size() == 1 && match.choices[0].id == 7); // close only: asked
    assert(MatchGame({}, "Anything").id == 0 && MatchGame({}, "Anything").choices.empty());
    // A year in brackets at the end is not part of the name; a year in the name is.
    assert(TrailingYear("Prince of Persia (2008)") == 2008 && TrailingYear("Paint Arena 3 [2022]") == 2022);
    assert(TrailingYear("FIFA 23") == 0 && TrailingYear("1-2-Switch") == 0 && TrailingYear("(2022)") == 0 &&
           TrailingYear("Game (1850)") == 0 && TrailingYear("Tetris 99") == 0);
    assert(NormalName("Prince of Persia (2008)") == "prince of persia");
    assert(NormalName("Paint Arena 3 [2022]") == "paint arena 3");
    assert(NormalName("FIFA 23") == "fifa 23" && NormalName("1-2-Switch") == "1 2 switch");
    assert(NormalName("(2022)") == "2022"); // a year that is the whole name stays
    // Several of a name: the one from the game's year, when it is known; else the verified one; else asked.
    const auto persia = SteamGridDbGames(R"js({"success":true,"data":[
        {"id":1,"name":"Prince of Persia","verified":true,"release_date":562032000},
        {"id":2,"name":"Prince of Persia (2008)","verified":false,"release_date":1228176000},
        {"id":3,"name":"Prince of Persia","verified":false}]})js");
    assert(persia[1].year == 2008);
    assert(MatchGame(persia, "Prince of Persia", 2008).id == 2);        // by its year
    assert(MatchGame(persia, "Prince of Persia").id == 1);              // year unknown: the verified one
    assert(MatchGame(persia, "Prince of Persia", 2015).id == 1);        // no game of that year: verified
    const auto arena = SteamGridDbGames(R"js({"success":true,"data":[
        {"id":4,"name":"Paint Arena 3 (2022)"},{"id":5,"name":"Paint Arena 3","release_date":1600000000}]})js");
    // No date known, but the console is: the remake, not the game it is made from; and no guess between two that are new.
    const std::vector<FoundGame> remade = {{11, "Forest Tale", true, 1998}, {12, "Forest Tale", true, 2026}};
    assert(MatchGame(remade, "Forest Tale").id == 0);
    assert(MatchGame(remade, "Forest Tale", 0, ConsoleYear(0x0400000000010000ull)).id == 12);
    assert(MatchGame(remade, "Forest Tale", 0, 1990).id == 0);
    GameMatch both = MatchGame(arena, "Paint Arena 3");
    assert(both.id == 0 && both.choices.size() == 2);                    // unknown year, none verified: asked
    assert(MatchGame(arena, "Paint Arena 3", 2022).id == 4);            // the year in its name counts
    assert(MatchGame(arena, "Paint Arena 3", 2020).id == 5);
    assert(SteamGridDbGames(R"({"success":false,"errors":["Invalid API key"]})").empty());
    assert(SteamGridDbHeroesUrl(5254).find("/heroes/game/5254?") != std::string::npos);
    assert(SteamGridDbGridsUrl(5254).find("/grids/game/5254?dimensions=920x430,460x215") != std::string::npos);
    // Pictures: scored by votes, style, size and language; only SteamGridDB's own.
    const auto heroes = SteamGridDbCandidates(R"({"success":true,"data":[
        {"id":1,"url":"https://cdn2.steamgriddb.com/hero/a.png","width":1920,"height":620,"style":"blurred","upvotes":12,"downvotes":0},
        {"id":2,"url":"http://cdn2.steamgriddb.com/hero/b.png"},
        {"id":3,"url":"https://elsewhere.example/hero/c.png"},
        {"id":4,"url":"https://cdn2.steamgriddb.com/hero/d.jpg","width":3840,"height":1240,"style":"alternate","upvotes":3,"downvotes":1},
        {"id":5,"url":"https://cdn2.steamgriddb.com/hero/e.jpg","width":1920,"height":620,"language":"ja","upvotes":20}]})",
                                              kBackground);
    assert(heroes.size() == 3);
    assert(heroes[0].url.ends_with("d.jpg") && heroes[0].score == 2 + 5 + 15);   // alternate, fills the screen
    assert(heroes[1].url.ends_with("a.png") && heroes[1].score == 12 - 30 + 10);  // blurred
    assert(heroes[2].url.ends_with("e.jpg") && heroes[2].score == 20 + 10 - 40);  // not English
    const auto grids = SteamGridDbCandidates(R"({"success":true,"data":[
        {"url":"https://cdn2.steamgriddb.com/grid/n.png","width":920,"height":430,"style":"no_logo","score":50},
        {"url":"https://cdn2.steamgriddb.com/grid/s.png","width":460,"height":215,"style":"alternate","score":1}]})", kCard);
    assert(grids.size() == 2 && grids[0].url.ends_with("s.png") && grids[1].score == 50 - 100 + 10);
    // Our own look: size, shape, not black, not flat.
    {
        const auto picture = [](int width, int height, auto colour) {
            std::vector<unsigned char> rgba(static_cast<std::size_t>(width) * height * 4);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    unsigned char* p = &rgba[(static_cast<std::size_t>(y) * width + x) * 4];
                    p[0] = p[1] = p[2] = colour(x, y);
                    p[3] = 255;
                }
            return rgba;
        };
        const auto varied = [](int x, int y) { return static_cast<unsigned char>((x * 7 + y * 3) % 256); };
        auto ok = picture(1920, 620, varied);
        assert(CheckPicture(ok.data(), 1920, 620, kBackground).empty());
        assert(!CheckPicture(ok.data(), 1920, 620, kCard).empty()); // a hero's shape is not a card's
        auto small = picture(960, 310, varied);
        assert(CheckPicture(small.data(), 960, 310, kBackground).starts_with("too small"));
        auto black = picture(1920, 620, [](int x, int) { return static_cast<unsigned char>(x < 100 ? 200 : 3); });
        assert(CheckPicture(black.data(), 1920, 620, kBackground) == "mostly black");
        auto drawing = picture(920, 430, [](int x, int y) { return static_cast<unsigned char>(x > 300 && x < 600 && y > 180 && y < 260 ? 250 : 90 + x % 9); });
        assert(CheckPicture(drawing.data(), 920, 430, kCard).starts_with("mostly one colour"));
        auto strip = picture(920, 430, varied);
        assert(CheckPicture(strip.data(), 920, 430, kCard).empty());
        for (int y = 0; y < 430; ++y)
            for (int x = 0; x < 60; ++x) {
                unsigned char* p = &strip[(static_cast<std::size_t>(y) * 920 + x) * 4];
                p[0] = 230, p[1] = 0, p[2] = 18;
            }
        assert(CheckPicture(strip.data(), 920, 430, kCard) == "a console's box strip at the left");
        auto corner = picture(920, 430, varied);
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 80; ++x) {
                unsigned char* p = &corner[(static_cast<std::size_t>(y) * 920 + x) * 4];
                p[0] = 230, p[1] = 0, p[2] = 18;
            }
        assert(CheckPicture(corner.data(), 920, 430, kCard) == "a console's logo in the corner");
        // The banner with the icon's colours comes first, one with a console's strip after all without.
        assert(Eden::BackgroundArt::SmallCopyUrl("https://cdn2.steamgriddb.com/grid/ab12.png") == "https://cdn2.steamgriddb.com/thumb/ab12.jpg");
        assert(Eden::BackgroundArt::SmallCopyUrl("https://cdn2.steamgriddb.com/hero/ab12.png") == "https://cdn2.steamgriddb.com/hero_thumb/ab12.jpg");
        assert(Eden::BackgroundArt::SmallCopyUrl("https://cdn2.steamgriddb.com/hero/ab12.png", true) == "https://cdn2.steamgriddb.com/thumb/ab12.jpg");
        assert(Eden::BackgroundArt::SmallCopyUrl("https://example.com/grid/ab12.png").empty());
        const auto painted = [&](int r, int g, int b, bool strip) {
            auto p = picture(460, 215, varied);
            for (int y = 0; y < 215; ++y)
                for (int x = 0; x < 460; ++x) {
                    unsigned char* c = &p[(static_cast<std::size_t>(y) * 460 + x) * 4];
                    const int v = (x / 9 + y / 7) % 40;
                    c[0] = static_cast<unsigned char>(r + v), c[1] = static_cast<unsigned char>(g + v), c[2] = static_cast<unsigned char>(b + v);
                    if (strip && x < 20) c[0] = 230, c[1] = 0, c[2] = 18;
                }
            return p;
        };
        const auto like = Eden::ArtRank::LookAtIcon(painted(20, 60, 200, false).data(), 460, 215);
        std::vector<Eden::ArtRank::Banner> banners;
        for (const auto& p : {painted(200, 90, 20, false), painted(20, 60, 200, true), painted(20, 60, 200, false)})
            banners.push_back(Eden::ArtRank::LookAtBanner(like, p.data(), 460, 215));
        assert(!banners[0].marked && banners[1].marked && !banners[2].marked);
        assert((Eden::ArtRank::Order(banners, {15, 15, 15}) == std::vector<int>{2, 0, 1}));
        assert((Eden::ArtRank::Order(banners, {15, 15, -40}) == std::vector<int>{0, 1, 2}));
        auto flat = picture(920, 430, [](int, int) { return static_cast<unsigned char>(120); });
        assert(CheckPicture(flat.data(), 920, 430, kCard) == "one flat colour");
        auto card = picture(920, 430, varied);
        assert(CheckPicture(card.data(), 920, 430, kCard).empty());
        assert(CheckPicture(card.data(), 920, 430, kSquare).starts_with("not a square"));
        auto square = picture(512, 512, varied);
        assert(CheckPicture(square.data(), 512, 512, kSquare).empty() && !CheckPicture(square.data(), 512, 512, kCard).empty());
        auto stamp = picture(128, 128, varied);
        assert(CheckPicture(stamp.data(), 128, 128, kSquare).starts_with("too small"));
        assert(ScoreCandidate({"", "alternate", "en", 512, 512}, kSquare) > ScoreCandidate({"", "no_logo", "en", 512, 512}, kSquare));
        assert(SteamGridDbListUrl(kSquare, 7).find("/grids/game/7?dimensions=512x512,1024x1024&") != std::string::npos);
    }
    assert(ValidKey("") && ValidKey("0123456789abcdef0123456789abcdef") && !ValidKey("abc def") &&
           !ValidKey(std::string(65, 'a')));

    // ---- sizes ----
    int w = 0, h = 0;
    KeptCardSize(1600, 800, 1920, &w, &h); // a card keeps its own shape
    assert(w == 1600 && h == 800);
    KeptCardSize(3200, 1800, 1920, &w, &h);
    assert(w == 1920 && h == 1080);
    KeptSize(1600, 900, 1920, &w, &h);
    assert(w == 1600 && h == 900); // never larger than the picture
    KeptSize(3840, 1240, 1920, &w, &h); // a SteamGridDB hero: its middle, 16:9
    assert(w == 1920 && h == 1080);
    KeptSize(1600, 800, 3840, &w, &h); // 2:1
    assert(w == 1422 && h == 799);

    // ---- files ----
    char folder_template[] = "/tmp/background-art-XXXXXX";
    const std::string covers = mkdtemp(folder_template);
    assert(::mkdir(Folder(covers).c_str(), 0777) == 0);
    const std::uint64_t id = 0x0400C3F00006E000ull;
    assert(CardPath(covers, id, kSteamGridDb) == covers + "/backgrounds/0400C3F00006E000-card-steamgriddb.tga");
    assert(ArtPath(covers, id, kSteamGridDb) == covers + "/backgrounds/0400C3F00006E000-background-steamgriddb.tga");
    assert(UserPicture(covers, id, kBackground).empty());
    Put(covers + "/0400c3f00006e000-background.png", 10);
    assert(UserPicture(covers, id, kBackground) == covers + "/0400c3f00006e000-background.png");
    Put(covers + "/0400C3F00006E000-background.jpg", 10);
    assert(UserPicture(covers, id, kBackground) == covers + "/0400C3F00006E000-background.jpg");
    assert(UserPicture(covers, id, kCard).empty());
    Put(covers + "/0400C3F00006E000-card.png", 10);
    assert(UserPicture(covers, id, kCard) == covers + "/0400C3F00006E000-card.png");
    // A kept background and card are SteamGridDB's; a card of a retired source (the console maker's website,
    // before) is not used, and goes with the blurred card made from it.
    assert(KeptArt(covers, id).empty() && KeptCard(covers, id).empty());
    Put(ArtPath(covers, id, kSteamGridDb), 100);
    assert(KeptArt(covers, id) == ArtPath(covers, id, kSteamGridDb));
    const std::string retired_card = Folder(covers) + "/0400C3F00006E000-card-nintendo.tga";
    const std::string retired_art = Folder(covers) + "/0400C3F00006E000-background-nintendo.tga";
    Put(retired_card, 100);
    Put(retired_art, 100);
    Put(CardBlurPath(covers, id), 100);
    assert(KeptCard(covers, id).empty());
    assert(PurgeRetired(covers) == 3 && !Exists(retired_card) && !Exists(retired_art) && !Exists(CardBlurPath(covers, id)));
    assert(Exists(ArtPath(covers, id, kSteamGridDb)) && PurgeRetired(covers) == 0);
    Put(CardPath(covers, id, kSteamGridDb), 100);
    assert(KeptCard(covers, id) == CardPath(covers, id, kSteamGridDb));
    assert(FallbackPath(covers, "/a/1.tga") != FallbackPath(covers, "/a/2.tga"));
    // A miss is a source's, for kMissRetryDays; a note names every source that had none.
    const std::time_t now = std::time(nullptr);
    const std::string miss = MissPath(covers, id, kCard);
    assert(miss.ends_with("-card.miss"));
    assert(!RecentMiss(miss, kSteamGridDb, now));
    assert(WriteMiss(miss, kSteamGridDb, now));
    assert(RecentMiss(miss, kSteamGridDb, now));
    assert(WriteMiss(miss, kSteamGridDb, now));
    assert(!RecentMiss(miss, kSteamGridDb, now + std::time_t{kMissRetryDays + 1} * 86400));
    // Trimming: unused for kUnusedDays goes; then the oldest past the budget.
    const std::string old_file = Folder(covers) + "/old.tga";
    Put(old_file, 100);
    Age(old_file, now - std::time_t{kUnusedDays + 1} * 86400);
    Age(ArtPath(covers, id, kSteamGridDb), now - 3600);
    assert(TrimCache(covers, now) == 1 && !Exists(old_file));
    assert(TrimCache(covers, now, 150) == 1 && !Exists(ArtPath(covers, id, kSteamGridDb)));
    // Touch renews a day-old file only.
    Age(CardPath(covers, id, kSteamGridDb), now - 2 * 86400);
    Touch(CardPath(covers, id, kSteamGridDb), now);
    assert(now - Modified(CardPath(covers, id, kSteamGridDb)) < 60);
    // The library: a game that left it takes its kept files and notes along; the player's own
    // pictures (in the covers folder), other games' files and unknown files stay.
    assert(TitleOfFile("0400C3F00006E000-card-steamgriddb.tga") == id && TitleOfFile("blur-0a0b0c0d.tga") == 0 &&
           TitleOfFile("0400c3f00006e000-card.tga") == 0);
    const std::uint64_t other = 0x0100152000022000ull;
    Put(CardPath(covers, other, kSteamGridDb), 10);
    Put(UserArtPath(covers, other), 10);
    Put(MissPath(covers, other, kBackground), 10);
    Put(covers + "/0100152000022000-background.jpg", 10);
    const std::string kept_blur = FallbackPath(covers, "/covers/a.tga"), lost_blur = FallbackPath(covers, "/covers/b.tga");
    Put(kept_blur, 10);
    Put(lost_blur, 10);
    Put(Folder(covers) + "/half.tga.new", 10);
    Put(Folder(covers) + "/notes.txt", 10);
    assert(PurgeOthers(covers, {id}, {kept_blur}) == 5);
    assert(!Exists(CardPath(covers, other, kSteamGridDb)) && !Exists(UserArtPath(covers, other)) &&
           !Exists(MissPath(covers, other, kBackground)) && !Exists(lost_blur) && !Exists(Folder(covers) + "/half.tga.new"));
    assert(Exists(covers + "/0100152000022000-background.jpg") && Exists(kept_blur) && Exists(Folder(covers) + "/notes.txt") &&
           Exists(CardPath(covers, id, kSteamGridDb)) && Exists(miss));
    // The decisions kept for a game: its own file, deleted with the game like the rest.
    {
        ArtState state;
        assert(!NeedsChoice(state));
        state.choices.push_back({1, "Tetris", false, 1989});
        assert(NeedsChoice(state));
        state.game = 1;
        state.game_name = "Tetris";
        state.game_chosen = true;
        state.kinds[kCard] = {2, 5, false, true, "https://cdn2.steamgriddb.com/grid/x.png", 1234};
        assert(NeedsChoice(state)); // pictures too close to call
        state.kinds[kCard].tied = {"https://cdn2.steamgriddb.com/grid/x.png", "https://cdn2.steamgriddb.com/grid/y.png"};
        state.kinds[kSquare] = {1, 3, false, true, "https://cdn2.steamgriddb.com/grid/s.png", 5};
        assert(SaveState(covers, id, state));
        ArtState again = LoadState(covers, id);
        assert(again.game == 1 && again.game_name == "Tetris" && again.game_chosen && again.choices.size() == 1 &&
               again.choices[0].year == 1989 && again.kinds[kCard].pick == 2 && again.kinds[kCard].picks == 5 &&
               again.kinds[kCard].unsure && again.kinds[kCard].url.ends_with("x.png") && again.kinds[kCard].at == 1234);
        assert(again.kinds[kCard].tied == state.kinds[kCard].tied && again.kinds[kBackground].tied.empty());
        assert(again.kinds[kSquare].pick == 1 && again.kinds[kSquare].url.ends_with("s.png"));
        again.kinds[kCard].pinned = true;
        assert(!NeedsChoice(again)); // (a square is not asked about)
        assert(TitleOfFile(StatePath(covers, id).substr(Folder(covers).size() + 1)) == id);
        // An update that asks for new pictures: only for one that was downloaded by an older app, and once.
        const std::uint64_t older = id + 0x20000;
        assert(again.kinds[kBackground].made == 0 && UserPicture(covers, older, kBackground).empty());
        assert(!FetchAgain(covers, older, kBackground, again.kinds[kBackground])); // (none is here: fetched as ever)
        const std::string behind = DownloadPath(covers, older, kBackground, kSteamGridDb), other = DownloadPath(covers, older, kBackground, kIiDb);
        for (const std::string& path : {behind, other}) {
            Put(path, 10);
            assert(FetchAgain(covers, older, kBackground, again.kinds[kBackground]));
            Put(UploadPath(covers, older, kBackground), 10); // the player's own: left alone
            assert(!FetchAgain(covers, older, kBackground, again.kinds[kBackground]));
            std::filesystem::remove(UploadPath(covers, older, kBackground));
            const std::string own = covers + "/" + TitleKey(older) + "-" + kKindNames[kBackground] + ".png";
            Put(own, 10);
            assert(!FetchAgain(covers, older, kBackground, again.kinds[kBackground]));
            std::filesystem::remove(own);
            assert(Exists(path));
            std::filesystem::remove(path);
        }
        Put(behind, 10);
        again.kinds[kBackground].made = kMade;
        assert(SaveState(covers, older, again) && LoadState(covers, older).kinds[kBackground].made == kMade);
        assert(!FetchAgain(covers, older, kBackground, LoadState(covers, older).kinds[kBackground]));
        std::filesystem::remove(behind);
        for (const Kind kind : {kCard, kSquare}) { // this update asks for backgrounds alone
            Put(DownloadPath(covers, older, kind, kSteamGridDb), 10);
            assert(!FetchAgain(covers, older, kind, ArtPick{}));
            std::filesystem::remove(DownloadPath(covers, older, kind, kSteamGridDb));
        }
        assert(again.match_rule == 0);
        // Names: what a file has in brackets goes; a name of one word is tried in its words.
        assert(SearchName("Two Words and More [0400000000000000]") == "Two Words and More" && SearchName("Two [a][v0] ") == "Two");
        assert(SearchName("[only]") == "[only]" && SearchName("Two] ") == "Two]");
        assert(SpacedName("TwoWords") == "Two Words" && SpacedName("OneTwoThree [x]") == "One Two Three");
        assert(SpacedName("Two Words").empty() && SpacedName("Word").empty() && SpacedName("WORD").empty() && SpacedName("").empty());
        assert(FoundBy("TwoWords", "Two Words") == "Two Words" && FoundBy("TwoWords", "TwoWords") == "TwoWords");
        assert(FoundBy("TwoWords", "Other") == "TwoWords" && FoundBy("Two Words", "Two Words") == "Two Words");
        assert(MatchGame({{7, "Two Words and More", true, 2026}, {8, "Two", true, 0}}, "Two Words and More [0400000000000000]").id == 7);
        assert(MatchGame({{1, "Two Words", true, 1993}, {2, "Two Words", true, 2026}, {3, "Two Words 64", true, 1997}}, "Two Words", 0, 2025).id == 2);
        // An upload comes before SteamGridDB's picture.
        Put(UploadPath(covers, id, kCard), 10);
        assert(KeptCard(covers, id) == UploadPath(covers, id, kCard));
        assert(PurgeOthers(covers, {}, {}) >= 2 && !Exists(StatePath(covers, id)) && !Exists(UploadPath(covers, id, kCard)));
    }
    std::filesystem::remove_all(covers);
    std::puts("background art: ok");
    return 0;
}
