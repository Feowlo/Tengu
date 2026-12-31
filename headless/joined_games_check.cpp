// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for joined_games.h: which file a game is started from while the ones it was made of are still there, what an
// old name leads to afterwards, and the list kept over starts and over a move of the game files.
#include "joined_games.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))
namespace fs = std::filesystem;
using namespace Eden::JoinedGames;

int main(int count, char** arguments) {
    CHECK(count == 2);
    const std::string work = arguments[1], files = work + "/games", list = work + "/joined-games.txt", settings = work + "/settings.json";
    fs::create_directories(files + "/roms");
    fs::create_directories(files + "/updates/deep");
    const auto save = [](const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; };
    const auto file = [](const std::string& path) {
        struct stat info {};
        CHECK(::stat(path.c_str(), &info) == 0);
        return File{path, static_cast<std::uint64_t>(info.st_size), static_cast<long long>(info.st_mtime)};
    };
    const std::string base = files + "/roms/A game.nsp", first = files + "/updates/one.nsp", second = files + "/updates/deep/two.nsp";
    save(base, "base"), save(first, "one"), save(second, "two");
    constexpr std::uint32_t kOld = 1245184, kNew = 1507328, kLater = 1900544;
    using Member = Book::Member;
    const std::vector<Member> both{{"A game.nsp", {}}, {"A game.nup", {kOld, kNew}}};
    {
        Book book(list, files);
        CHECK(book.All().empty() && book.Now("A game.nsp") == "A game.nsp" && book.Now("gone.nsp") == "gone.nsp" && book.TileKey("A game.nup") == "A game.nup");
        CHECK(book.Whole(both, {kNew, kOld}).empty()); // (another .nup than one made here: as ever)
        CHECK(book.Put({"A game.nup", 0x0100ABCD12340000, false, {file(base), file(first), file(second)}}));
        // Noted, but not there: it leads nowhere.
        fs::rename(base, base + ".away");
        CHECK(book.Now("A game.nsp") == "A game.nsp");
        fs::rename(base + ".away", base);
        save(files + "/roms/A game.nup", "both");
        CHECK(book.Now("A game.nsp") == "A game.nsp"); // still there itself
        // The one with everything stands for all; not when an update has come since, or the game's file is another one.
        CHECK(book.Whole(both, {kNew, kOld}) == "A game.nup" && book.Whole(both, {}) == "A game.nup");
        CHECK(book.Whole(both, {kLater, kNew, kOld}).empty());
        CHECK(book.Whole({{"A game.nsp", {}}, {"A game.nup", {kNew}}}, {kNew, kOld}).empty()); // (an update was taken out)
        CHECK(book.Whole({{"A game.nsp", {}}, {"A game.nup", {kOld, kNew}}, {"Another.xci", {}}}, {}).empty());
        CHECK(book.Whole({{"A game.nup", {kOld, kNew}}}, {}) == "A game.nup" && book.Whole({{"A game.nup", {}}}, {}).empty());
        save(base, "changed");
        CHECK(book.Whole(both, {}).empty());
        // A second one, with the later update: it stands for the first too.
        CHECK(book.Put({"A game (2).nup", 0x0100ABCD12340000, false, {file(base), file(first), file(second)}}));
        std::vector<Member> three = both;
        three.push_back({"A game (2).nup", {kOld, kNew, kLater}});
        CHECK(book.Whole(three, {kLater, kNew, kOld}) == "A game (2).nup");
        CHECK(book.Forget("A game (2).nup") && book.Forget("never.nup") && book.All().size() == 1);
        book.Started("A game.nup");
        book.Started("never.nup");
        // A name that would break the list is not taken.
        CHECK(!book.Put({"bad\nname.nup", 1, false, {}}) && book.All().size() == 1);
    }
    // The next start, with the game files somewhere else and the old ones deleted.
    fs::rename(files, work + "/moved");
    const std::string moved = work + "/moved";
    Book book(list, moved);
    const Record record = book.Find("A game.nup");
    CHECK(record.started && record.title == 0x0100ABCD12340000 && record.files.size() == 3 && record.files[2].path == moved + "/updates/deep/two.nsp");
    CHECK(record.files[1].Here() && !record.files[0].Here()); // (that one was written over)
    fs::remove(moved + "/roms/A game.nsp");
    CHECK(book.Now("A game.nsp") == "A game.nup" && book.Now("one.nsp") == "one.nsp");
    CHECK(book.NowPath(moved + "/roms/A game.nsp") == moved + "/roms/A game.nup" && book.NowPath("/else/A game.nsp") == "/else/A game.nsp" && book.NowPath("").empty());
    CHECK(book.TileKey("A game.nup") == "A game.nsp" && book.TileKey("A game.nsp") == "A game.nsp");
    // A game on a USB drive: its one file lies beside it, also when the drive has another number.
    {
        Drives() = work + "/usb";
        const std::string drive = work + "/usb0/games/deep";
        fs::create_directories(drive);
        save(drive + "/B game.xci", "base of b");
        CHECK(book.Put({"B game.nup", 7, false, {file(drive + "/B game.xci")}}));
        const Record there = book.Find("B game.nup");
        CHECK(book.Place(there) == drive + "/B game.nup" && book.Is(there.files[0], "B game.xci") && !book.Is(there.files[0], "A game.nsp"));
        save(drive + "/B game.nup", "one");
        const std::vector<Member> pair{{"B game.xci", {}}, {"B game.nup", {kNew}}};
        CHECK(book.Now("B game.xci") == "B game.xci" && book.Whole(pair, {}) == "B game.nup" && book.TileKey("B game.nup") == "B game.xci");
        fs::rename(work + "/usb0", work + "/usb3");
        const std::string now = work + "/usb3/games/deep";
        CHECK(Book(list, moved).Find("B game.nup").files[0].Here() && book.Place(there) == now + "/B game.nup" && book.Whole(pair, {}) == "B game.nup");
        CHECK(book.NowPath(drive + "/B game.xci") == now + "/B game.xci" && OnDrive(there.files[0].path) == now + "/B game.xci");
        // A copy of the drive has the lower number: what is deleted is what lies beside the .nup that was found.
        const std::string copy = work + "/usb1/games/deep";
        fs::create_directories(copy);
        fs::copy_file(now + "/B game.xci", copy + "/B game.xci");
        fs::last_write_time(copy + "/B game.xci", fs::last_write_time(now + "/B game.xci"));
        const Record both_there = book.Find("B game.nup");
        CHECK(OnDrive(both_there.files[0].path) == copy + "/B game.xci" && book.PathNow(both_there, both_there.files[0]) == now + "/B game.xci" &&
              book.Here(both_there, both_there.files[0]));
        fs::remove_all(work + "/usb1");
        fs::remove(now + "/B game.xci");
        CHECK(!book.Here(both_there, both_there.files[0]));
        CHECK(book.Now("B game.xci") == "B game.nup" && book.NowPath(drive + "/B game.xci") == now + "/B game.nup" && !there.files[0].Here());
        fs::remove_all(work + "/usb3"); // (not plugged in)
        CHECK(book.Now("B game.xci") == "B game.xci" && book.NowPath(drive + "/B game.xci") == drive + "/B game.xci");
        CHECK(BehindDrive(work + "/usb9/x").empty() && BehindDrive(work + "/usb").empty() && BehindDrive("/data/usb0/x").empty());
        CHECK(book.Forget("B game.nup"));
        // One in roms/ whose old files are gone goes to a drive and back.
        fs::create_directories(drive);
        save(moved + "/roms/C game.nup", "one");
        CHECK(book.Put({"C game.nup", 9, true, {{moved + "/roms/C game.xci", 4, 5}, {moved + "/updates/c.nsp", 4, 5}}}));
        fs::rename(moved + "/roms/C game.nup", drive + "/C game (2).nup");
        book.Moved("C game.nup", drive + "/C game (2).nup");
        const Record away = book.Find("C game (2).nup");
        CHECK(away.started && book.Place(away) == drive + "/C game (2).nup" && book.Now("C game.xci") == "C game (2).nup" && book.TileKey("C game (2).nup") == "C game.xci");
        fs::rename(drive + "/C game (2).nup", moved + "/roms/C game.nup");
        book.Moved("C game (2).nup", moved + "/roms/C game.nup");
        CHECK(book.Place(book.Find("C game.nup")) == moved + "/roms/C game.nup" && book.Now("C game.xci") == "C game.nup" && book.Forget("C game.nup"));
        fs::remove_all(work + "/usb0"), fs::remove(moved + "/roms/C game.nup");
    }
    // A list cut short is read as far as it goes.
    save(list, "J\t0100ABCD12340000\t1\tA game.nup\nF\t4\t5\troms/A ga");
    CHECK(Book(list, moved).Find("A game.nup").files.empty());

    // The last games under the new name, each once.
    CHECK(Eden::SaveRecentGame("Other.xci", settings) && Eden::SaveRecentGame("A game.nsp", settings) && Eden::SaveLastGame("A game.nsp", settings));
    Eden::RenameRecentGame("A game.nsp", "A game.nup", settings);
    CHECK(Eden::LoadLastGame(settings) == "A game.nup" && Eden::LoadRecentGames(settings) == (std::vector<std::string>{"A game.nup", "Other.xci"}));
    CHECK(Eden::SaveRecentGame("A game.nsp", settings));
    Eden::RenameRecentGame("A game.nsp", "A game.nup", settings);
    CHECK(Eden::LoadRecentGames(settings) == (std::vector<std::string>{"A game.nup", "Other.xci"}));
    std::puts("joined_games PASS");
    return 0;
}
