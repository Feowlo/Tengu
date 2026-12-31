// SPDX-License-Identifier: GPL-3.0-or-later
// The pictures of the games on the PS5's home screen (tile_art.h) on a PC: where each comes from, that a square is
// asked for only when a game has none, and the wide picture as a file.
#undef NDEBUG
#include "tile_art.h"

#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <sys/resource.h>

using namespace Eden;
using namespace Eden::TileArt;

namespace {
void Put(const std::string& path, const std::string& data) { assert(HomeTiles::WriteFile(path, data)); }
bool Has(const std::vector<std::string>& list, const std::string& path) {
    return std::find(list.begin(), list.end(), path) != list.end();
}

// What the launcher does with a library: the first picture that is there is the game's cover; a square is asked for
// where there is none. Returns how many requests that makes.
struct Library {
    std::string covers;
    HomeTiles::Registry registry;
    std::vector<HomeTiles::Game> games;
    std::set<std::uint64_t> blank;
    bool downloads = true;

    void Read(const std::string& path, std::uint64_t title, bool folder, bool icon_inside, bool readable = true) {
        HomeTiles::Game game{path.substr(path.rfind('/') + 1), "Game", path, {}, title};
        for (const std::string& own : OwnSquares(path, folder))
            if (game.cover.empty() && HomeTiles::IsFile(own)) game.cover = own;
        if (folder)
            for (const std::string& inside : FolderIcons(path))
                if (game.cover.empty() && HomeTiles::IsFile(inside)) game.cover = inside;
        if (game.cover.empty() && icon_inside && readable) game.cover = "the game's icon";
        if (game.cover.empty() && readable) blank.insert(title);
        games.push_back(std::move(game));
    }
    int Requests(std::time_t now, bool again = false) const {
        const auto missing = SquaresMissing(games, blank);
        int asked = 0;
        for (const HomeTiles::Game& game : games)
            asked += downloads && AskForSquare(covers, game.title_id, missing.contains(game.title_id), again, now);
        return asked;
    }
};

void Squares(const std::string& root) {
    namespace Art = BackgroundArt;
    // The game's folder, whatever program starts it.
    assert(FolderOf("/roms/A Game/exefs/main") == "/roms/A Game" && FolderOf("/roms/A Game/base/exefs/main") == "/roms/A Game");
    assert(FolderOf("/roms/A Game/updates/65536/exefs/main") == "/roms/A Game" && FolderOf("/roms/a.nsp").empty());
    // Beside the game, with its name; dots of folders are no extensions.
    assert(Has(OwnSquares("/roms/v1.2/a.nsp", false), "/roms/v1.2/a.png") && !Has(OwnSquares("/roms/v1.2/a", false), "/roms/v1.png"));
    assert(Has(OwnSquares("/roms/v1.2/a", false), "/roms/v1.2/a.jpg"));
    assert(Has(OwnSquares("/roms/A v1.0", true), "/roms/A v1.0.png") && Has(OwnSquares("/roms/A v1.0", true), "/roms/A v1.0/cover.jpg"));

    const std::string roms = root + "/roms";
    for (const std::string& folder : {roms, roms + "/dump", roms + "/dump/control", roms + "/mine", root + "/covers", Art::Folder(root + "/covers")})
        assert(HomeTiles::MakeFolder(folder));
    Put(roms + "/beside.png", "a picture");
    Put(roms + "/mine/cover.jpg", "a picture");
    Put(roms + "/dump/control/icon_AmericanEnglish.dat", "an icon");
    const std::time_t now = std::time(nullptr);
    Library library{root + "/covers", {}, {}, {}, true};
    library.registry.all = true;
    // A picture beside the game, in its folder, in its control folder, inside its file; a game that could not be read;
    // one that is not known by its title: nothing is asked for any of them, also not when the player asks for art again.
    library.Read(roms + "/beside.nsp", 1, false, false);
    library.Read(roms + "/mine", 2, true, false);
    library.Read(roms + "/dump", 3, true, false);
    library.Read(roms + "/inside.nsp", 4, false, true);
    library.Read(roms + "/locked.nsp", 5, false, true, false);
    library.Read(roms + "/unknown.nsp", 0, false, false);
    assert(library.games[0].cover == roms + "/beside.png" && library.games[2].cover.ends_with(".dat"));
    assert(library.Requests(now) == 0 && library.Requests(now, true) == 0);
    // One with none: asked for when downloads are allowed, on the home screen or not (the menu shows it too).
    library.Read(roms + "/none.nup", 6, false, false);
    assert(library.Requests(now) == 1);
    library.downloads = false;
    assert(library.Requests(now) == 0);
    library.downloads = true;
    library.registry.all = false;
    assert(library.Requests(now) == 1);
    library.registry.entries.push_back({"none.nup", {}, HomeTiles::Choice::add, {}, {}, {}, false}); // added later
    assert(library.Requests(now) == 1);
    // SteamGridDB has none: not asked again for a while, but when the player asks.
    assert(Art::WriteMiss(Art::MissPath(library.covers, 6, Art::kSquare), Art::kSteamGridDb, now));
    assert(library.Requests(now) == 0 && library.Requests(now, true) == 1 && library.Requests(now + 15 * 86400) == 1);
    // The tile shows the app's icon until the square is here; then that, and it is not asked for twice.
    HomeTiles::Game& none = library.games.back();
    Fill(library.covers, library.blank, now, none);
    assert(none.cover.empty());
    Put(Art::SquarePath(library.covers, 6), "a square");
    assert(library.Requests(now + 15 * 86400) == 0 && library.Requests(now, true) == 0);
    Fill(library.covers, library.blank, now, none);
    assert(none.cover == Art::SquarePath(library.covers, 6));
    // A square that was kept is no icon for a game that has its own by now.
    HomeTiles::Game own = none;
    own.cover = roms + "/none.png";
    Fill(library.covers, library.blank, now, own);
    assert(own.cover == roms + "/none.png");
}

void Backgrounds(const std::string& covers) {
    namespace Art = BackgroundArt;
    const std::time_t now = std::time(nullptr);
    const auto of = [&](std::uint64_t title) {
        HomeTiles::Game game{"g", "G", "/g", "cover", title};
        Fill(covers, {}, now, game);
        return game;
    };
    assert(!of(0).picture_known);
    assert(of(7).picture.empty() && of(7).picture_known);
    // The blurred stand-in is no background for a tile.
    Put(Art::CardBlurPath(covers, 7), "blurred");
    assert(of(7).picture.empty());
    Put(Art::ArtPath(covers, 7, Art::kSteamGridDb), "downloaded");
    assert(of(7).picture == Art::ArtPath(covers, 7, Art::kSteamGridDb) && !of(7).own_picture);
    // Its whole copy, where there is one; not when the background itself is gone.
    const std::string whole = Art::WholePath(Art::ArtPath(covers, 7, Art::kSteamGridDb));
    Put(whole, "whole");
    assert(whole.ends_with("-background-steamgriddb-whole.tga") && of(7).picture == whole);
    assert(std::remove(Art::ArtPath(covers, 7, Art::kSteamGridDb).c_str()) == 0 && of(7).picture.empty());
    Put(Art::ArtPath(covers, 7, Art::kSteamGridDb), "downloaded");
    // The player's own comes first; until its copy is made nothing is known.
    Put(covers + "/" + Art::TitleKey(7) + "-background.jpg", "own");
    assert(of(7).picture.empty() && !of(7).picture_known);
    Put(Art::UserArtPath(covers, 7), "own, kept");
    assert(of(7).picture == Art::UserArtPath(covers, 7) && of(7).own_picture && of(7).picture_known);
}

void Written(const std::string& root) {
    HomeArt::Picture picture{1920, 1080, std::vector<std::uint8_t>(1920u * 1080 * 4, 255)};
    for (std::size_t i = 0; i < picture.rgba.size(); ++i)
        if (i % 4 != 3) picture.rgba[i] = static_cast<std::uint8_t>(i / 7 % 200 + 20);
    const std::string dds = root + "/pic0.dds";
    assert(Room(root) && Room(root + "/not there"));
    int steps = 0;
    const auto began = std::chrono::steady_clock::now();
    assert(WriteBackground(picture, dds, [&] { return ++steps > 0; }));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    std::string file;
    assert(HomeTiles::ReadFile(dds, &file) && file.size() == Bc7::kHeaderSize + 3840u * 2160 && steps == 540);
    std::printf("one background: %lld ms, %zu bytes\n", static_cast<long long>(took), file.size());
    std::uint8_t header[Bc7::kHeaderSize];
    Bc7::Header(3840, 2160, header);
    assert(std::memcmp(header, file.data(), sizeof(header)) == 0);
    // The launcher closes: it ends at once, and the picture that is there stays.
    steps = 0;
    assert(!WriteBackground(picture, dds, [&] { return ++steps < 3; }) && steps == 3 && HomeTiles::IsFile(dds));
    // The disk is full in the middle of it: nothing is left behind, and the earlier picture stays.
    const rlimit whole{RLIM_INFINITY, RLIM_INFINITY}, small{1u << 20, RLIM_INFINITY};
    std::signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
    assert(!WriteBackground(picture, dds, [] { return true; }));
    assert(setrlimit(RLIMIT_FSIZE, &whole) == 0);
    assert(!HomeTiles::Exists(dds + ".new") && HomeTiles::ReadFile(dds, &file) && file.size() > 8'000'000);
    picture.rgba.resize(8);
    assert(!WriteBackground(picture, dds, [] { return true; }));
}

void Answers() {
    using Status = HomeArt::Answer::Status;
    const auto of = [](Status status, std::vector<HomeArt::Copy> copies) { return Renewed({status, {}, std::move(copies)}); };
    assert(of(Status::done, {}) == HomeTiles::Renewed::done);
    assert(of(Status::done, {{"a", 0, 1, 1}}) == HomeTiles::Renewed::done);
    assert(of(Status::done, {{"a", 0, 1, 1}, {"b", 28, 0, 0}}) == HomeTiles::Renewed::failed);
    assert(of(Status::failed, {}) == HomeTiles::Renewed::failed);
    assert(of(Status::no_loader, {}) == HomeTiles::Renewed::no_helper);
}
} // namespace

int main() {
    char scratch[] = "/tmp/tile-art-check.XXXXXX";
    assert(mkdtemp(scratch) != nullptr);
    const std::string root = scratch;
    Squares(root);
    Backgrounds(root + "/covers");
    Written(root);
    Answers();
    std::filesystem::remove_all(root);
    std::puts("tile art PASS");
    return 0;
}
