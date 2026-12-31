// SPDX-License-Identifier: GPL-3.0-or-later
// The games on the PS5 home screen (home_tiles.h) against a folder on the PC: the tiles made,
// renewed and taken away as the library and the choices change, their title IDs, and what
// ShadowMountPlus is told.
#undef NDEBUG
#include "home_tiles.h"
extern "C" {
#include "home_forwarder/forward_request.h"
}

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using namespace Eden::HomeTiles;

namespace {
std::string Read(const std::string& path) {
    std::string data;
    assert(ReadFile(path, &data));
    return data;
}
void Put(const std::string& path, const std::string& data) {
    assert(WriteFile(path, data));
}

// The backgrounds (Pictures): made with their tile or after it, taken over by the console, changed, gone.
void Backgrounds(const Paths& given, const IconWriter& icon, const std::string& root) {
    Paths paths = given;
    paths.registry = root + "/pictures.txt";
    paths.tiles_root = root + "/pictures";
    paths.taken_off = root + "/taken-off.txt";
    assert(MakeFolder(paths.tiles_root));
    std::vector<std::string> uninstalled;
    int scans = 0, answer = 200, made = 0, renewed = 0;
    const Post post = [&](const char* route, const std::string& body, std::string*) {
        if (std::string{route} == "/api/v1/scan") ++scans;
        else uninstalled.push_back(body);
        return std::string{route} == "/api/v1/scan" ? 200 : answer;
    };
    bool full = false, newer = false;
    bool before_app = false; // the background was there before param.json was
    Renewed copied = Renewed::done;
    Pictures pictures;
    pictures.make = [&](const std::string& from, const std::string& dds) {
        if (full) return false;
        ++made;
        before_app = !Exists(dds.substr(0, dds.rfind('/')) + "/param.json");
        return WriteFile(dds, "dds of " + Read(from));
    };
    pictures.renew = [&](const std::string&) {
        ++renewed;
        return copied;
    };
    pictures.newer = [&] { return newer; };
    std::vector<Game> games = {{"one.nsp", "One", "/roms/one.nsp", root + "/covers/a.tga", 1},
                               {"two.nsp", "Two", "/roms/two.nsp", "", 2}};
    for (Game& game : games) game.picture_known = true;
    Registry registry;
    registry.all = true;
    Outcome outcome;
    const auto sync = [&] {
        uninstalled.clear();
        scans = made = renewed = 0;
        assert(Save(paths.registry, registry));
        registry = Load(paths.registry); // everything it needs is in the file
        outcome = Sync(paths, registry, games, true, icon, post, {}, pictures);
    };
    const auto dds = [&](const char* file) { return paths.tiles_root + "/" + registry.Find(file)->folder + "/sce_sys/pic0.dds"; };
    const auto quiet = [&] { return made == 0 && renewed == 0 && scans == 0 && uninstalled.empty() && outcome.changed == 0; };

    // The tiles an earlier version made: its list says nothing of names and pictures.
    registry.entries = {{"one.nsp", "PPSA96010", Choice::follow, "PPSA96010 - One", LookOf(paths, games[0]), FilesOf(paths, "PPSA96010", games[0]), false}};
    assert(WriteTile(paths, "PPSA96010 - One", "PPSA96010", games[0], icon));
    sync();
    // No background: nothing is written, nothing asked; the other game's tile is made without one.
    assert(outcome.made == 1 && outcome.changed == 0 && made == 0 && uninstalled.empty() && !Exists(dds("one.nsp")) && !Exists(dds("two.nsp")));
    sync();
    assert(quiet());

    // A background has come for a tile that is there: written, and the tile is found again with it (the console
    // takes a first background in only so), once.
    Put(root + "/covers/bg.tga", "background");
    games[0].picture = root + "/covers/bg.tga";
    answer = 409; // while the app is open
    sync();
    assert(made == 1 && outcome.changed == 1 && Read(dds("one.nsp")) == "dds of background" && uninstalled.size() == 1 && renewed == 0);
    assert(registry.Find("one.nsp")->unregister);
    // The helper did it after the app closed: not a second time.
    Put(paths.taken_off, "PPSA96010\n");
    sync();
    assert(quiet() && !registry.Find("one.nsp")->unregister && !Exists(paths.taken_off));
    answer = 200;
    // Only used again (another time, the same picture): nothing.
    assert(utimensat(AT_FDCWD, games[0].picture.c_str(), nullptr, 0) == 0);
    sync();
    assert(quiet());

    // Another picture: made again, and only the console's copies are renewed. Without a helper that waits.
    Put(root + "/covers/bg.tga", "another one");
    copied = Renewed::no_helper;
    sync();
    assert(made == 1 && Read(dds("one.nsp")) == "dds of another one" && uninstalled.empty() && renewed == 1);
    copied = Renewed::failed;
    sync();
    assert(made == 0 && renewed == 1 && registry.Find("one.nsp")->renew);
    copied = Renewed::done;
    sync();
    assert(made == 0 && renewed == 1 && !registry.Find("one.nsp")->renew);
    sync();
    assert(quiet());

    // The icon alone changes (a square that came later): the console's copy is renewed, the tile stays.
    games[1].cover = root + "/covers/square.tga";
    Put(games[1].cover, "square");
    sync();
    assert(outcome.changed == 1 && renewed == 1 && uninstalled.empty());
    assert(Read(paths.tiles_root + "/" + registry.Find("two.nsp")->folder + "/sce_sys/icon0.png") == "square");

    // The disk is full: the tile is as it was, and it is tried again.
    Put(root + "/covers/bg2.tga", "background 2");
    games[1].picture = root + "/covers/bg2.tga";
    full = true;
    sync();
    assert(!Exists(dds("two.nsp")) && uninstalled.empty() && outcome.failed == 0 && registry.Find("two.nsp")->picture.empty());
    full = false;
    sync();
    assert(made == 1 && Exists(dds("two.nsp")) && uninstalled.size() == 1);

    // A new tile has its background before it is an app; another one of the same game takes that over.
    games.push_back({"two.nsp?version=x", "Two x", "/roms/two.nsp?version=x", "", 2, games[1].picture, false, true});
    games.push_back({"four.nsp", "Four", "/roms/four.nsp", "", 4, root + "/covers/bg4.tga", true, true});
    Put(root + "/covers/bg4.tga", "background 4");
    sync();
    assert(outcome.made == 2 && made == 1 && before_app && uninstalled.empty() && scans == 1);
    assert(Read(dds("two.nsp?version=x")) == "dds of background 2" && Read(dds("four.nsp")) == "dds of background 4");

    // A download that is no longer kept: the tile keeps what it has. So does the player's own while it is not known
    // (its copy is still to be made); once it is gone for good, the tile has none.
    games[0].picture.clear();
    games[3].picture.clear();
    games[3].picture_known = false;
    sync();
    assert(quiet() && Exists(dds("one.nsp")) && Exists(dds("four.nsp")));
    games[3].picture_known = true;
    sync();
    assert(!Exists(dds("four.nsp")) && uninstalled.size() == 1 && Exists(dds("one.nsp")));

    // Waiting to be found again, taken away, and wanted after all: it still waits.
    Put(root + "/covers/bg4.tga", "background 4");
    games[3].picture = root + "/covers/bg4.tga";
    answer = 409;
    sync();
    assert(registry.Find("four.nsp")->unregister);
    registry.Find("four.nsp")->choice = Choice::never;
    sync();
    registry.Find("four.nsp")->choice = Choice::follow;
    sync();
    assert(registry.Find("four.nsp")->unregister && !registry.Find("four.nsp")->removing);
    // Taken off by the helper with its folder: the list knows, and the ID is asked for no more.
    registry.Find("four.nsp")->choice = Choice::never;
    sync();
    const std::string id = registry.Find("four.nsp")->id, tile = paths.tiles_root + "/" + registry.Find("four.nsp")->folder;
    assert(Exists(tile + "/sce_sys/pic0.dds") && RemoveTile(paths, registry.Find("four.nsp")->folder) && !Exists(tile));
    Put(paths.taken_off, id + "\n");
    sync();
    assert(uninstalled.empty() && registry.Find("four.nsp")->folder.empty() && registry.Find("four.nsp")->picture.empty());

    // Something was chosen meanwhile: the run ends after the tile it is at, and takes nothing away.
    answer = 200;
    for (const char* file : {"one.nsp", "two.nsp"}) assert(RemoveTile(paths, registry.Find(file)->folder)), registry.Find(file)->Forget();
    games.pop_back();
    newer = true;
    sync();
    assert(outcome.made == 1 && outcome.removed == 0);
    newer = false;
    sync();
    assert(outcome.made == 1);
}
} // namespace

int main() {
    // The steps of every run are written down (the console's log): here they are only counted.
    int traced = 0;
    Tracer() = [&](const std::string& text) { traced += text.empty() ? 0 : 1; };
    // A tile's files are made with the rights the console wants (nothing changes them afterwards).
    umask(0);
    char scratch[] = "/tmp/home-tiles-check.XXXXXX";
    assert(mkdtemp(scratch) != nullptr);
    const std::string root = scratch;
    Paths paths;
    paths.registry = root + "/home-tiles.txt";
    paths.tiles_root = root + "/homebrew";
    paths.forwarder = root + "/app/forwarder";
    paths.libc = root + "/app/sce_module/libc.prx";
    paths.fallback_icon = root + "/app/sce_sys/icon0.png";
    paths.registered = root + "/user-app";
    for (const char* folder : {"/homebrew", "/app", "/app/forwarder", "/app/sce_module", "/app/sce_sys", "/user-app", "/covers"})
        assert(MakeFolder(root + folder));
    assert(!Available(paths));
    Put(paths.forwarder + "/eboot.bin", "forwarder 1");
    Put(paths.forwarder + "/forward-launch.elf", "helper 1");
    Put(paths.libc, "libc");
    Put(paths.fallback_icon, "app icon");
    assert(Available(paths));
    Put(root + "/covers/a.tga", "cover a");

    // Names and IDs.
    assert(OwnId("PPSA96000") && OwnId("PPSA97999") && !OwnId("PPSA73648") && !OwnId("PPSA95999") && !OwnId("CUSA96000") &&
           !OwnId("PPSA9600"));
    assert(OwnFolder("PPSA96000") && OwnFolder("PPSA96000 - A Game") && !OwnFolder("PPSA73648 - EglantinePS5") &&
           !OwnFolder("PPSA96000/x") && !OwnFolder("PPSA96000 - ..") && !OwnFolder("PPSA96000x"));
    assert(FolderName("Pok\xc3\xa9mon: Let's Go / Eevee!") == "Pok mon Let's Go Eevee!");
    assert(FolderName("\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80") == "Game");
    assert(TitleName("Pok\xc3\xa9mon\n\"A\"") == "Pok\xc3\xa9mon \"A\"");
    assert(TitleName("bad \xff\xc3 bytes") == "bad  bytes");
    assert(TitleName(std::string(200, 'a')).size() == 120);
    assert(JsonString("a\"b\\c") == "\"a\\\"b\\\\c\"");
    const std::string param = ParamJson("PPSA96123", "Karla \"Kart\"");
    assert(param.find("\"titleId\": \"PPSA96123\"") != std::string::npos);
    assert(param.find("\"conceptId\": \"96123\"") != std::string::npos);
    assert(param.find("\"contentId\": \"UP9000-PPSA96123_00-EGLANTINETILE000\"") != std::string::npos);
    assert(param.find("\"titleName\": \"Karla \\\"Kart\\\"\"") != std::string::npos);

    std::vector<std::pair<std::string, std::string>> posts;
    int answer = 200;
    std::string scan_reply = "{\"status\":0,\"scan_queued\":true,\"scan_deferred\":false}";
    const Post post = [&](const char* route, const std::string& body, std::string* reply) {
        posts.emplace_back(route, body);
        if (reply) *reply = std::string{route} == "/api/v1/scan" ? scan_reply : "{}";
        return answer;
    };
    int icons = 0;
    const IconWriter icon = [&](const std::string& cover, const std::string& png) {
        ++icons;
        return CopyFile(cover, png);
    };
    std::vector<Game> games = {{"A Game.nsp", "A Game", "/roms/A Game.nsp", root + "/covers/a.tga"},
                               {"b.nup", "B: The \"Sequel\"", "/roms/b.nup", ""},
                               {"c.xci", "C", "/roms/c.xci", ""}};

    // Nothing asked for: nothing made, nobody told.
    Registry registry = Load(paths.registry);
    Outcome outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.made == 0 && !outcome.asked && posts.empty() && registry.entries.empty());

    // One game chosen: its tile alone.
    registry.entries.push_back({"A Game.nsp", {}, Choice::add, {}, {}, {}, false});
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.made == 1 && outcome.failed == 0 && outcome.asked && outcome.answered && !outcome.deferred);
    assert(posts.size() == 1 && posts[0].first == "/api/v1/scan");
    const Entry a = *registry.Find("A Game.nsp");
    assert(OwnId(a.id) && a.folder == a.id + " - A Game" && registry.Tiles() == 1);
    const std::string tile_a = paths.tiles_root + "/" + a.folder;
    assert(TileThere(paths, a.folder));
    assert(Read(tile_a + "/eboot.bin") == "forwarder 1" && Read(tile_a + "/forward-launch.elf") == "helper 1");
    assert(Read(tile_a + "/sce_module/libc.prx") == "libc" && Read(tile_a + "/sce_sys/icon0.png") == "cover a");
    assert(Read(tile_a + "/forward.txt") == "rom=/roms/A Game.nsp\nexit-after-game=1\nid=" + a.id + "\napp=PPSA73648\n");
    assert(Read(tile_a + "/sce_sys/param.json").find("\"titleName\": \"A Game\"") != std::string::npos);
    struct stat info {};
    assert(stat((tile_a + "/eboot.bin").c_str(), &info) == 0 && (info.st_mode & 0777) == 0777);
    assert(Save(paths.registry, registry));

    // The tile's programs read what was written for them (home_forwarder/forward_request.h).
    {
        const std::string text = Read(tile_a + "/forward.txt");
        forward_request request;
        assert(forward_parse(text.data(), text.size(), &request) == 1);
        assert(std::string{request.rom} == "/roms/A Game.nsp" && std::string{request.id} == a.id &&
               std::string{request.app} == "PPSA73648" && request.exit_after_game == 1);
        char rom_argument[FORWARD_ROM + 8];
        const char* argv[3];
        forward_arguments(&request, rom_argument, sizeof(rom_argument), argv);
        assert(std::string{argv[0]} == "--rom=/roms/A Game.nsp" && std::string{argv[1]} == "--exit-after-game" && argv[2] == nullptr);
        const std::string sent = text + "\ngo\n"; // as the helper gets it
        assert(forward_parse(sent.data(), sent.size() - 3, &request) == 1 && std::string{request.rom} == "/roms/A Game.nsp");
        const std::string other = "rom=/x\napp=PPSA12345\n";
        assert(forward_parse(other.data(), other.size(), &request) == 0);
        const std::string none = "id=PPSA96000\napp=PPSA73648\n";
        assert(forward_parse(none.data(), none.size(), &request) == 0);
        const std::string longest = "rom=/" + std::string(FORWARD_ROM - 2, 'a') + "\napp=PPSA73648\n";
        assert(forward_parse(longest.data(), longest.size(), &request) == 1 && std::strlen(request.rom) == FORWARD_ROM - 1);
        const std::string too_long = "rom=/" + std::string(FORWARD_ROM, 'a') + "\napp=PPSA73648\n";
        assert(forward_parse(too_long.data(), too_long.size(), &request) == 0);
    }

    // The same again: nothing to do.
    posts.clear();
    registry = Load(paths.registry);
    assert(registry.entries.size() == 1 && registry.Find("A Game.nsp")->id == a.id && registry.Find("A Game.nsp")->folder == a.folder);
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.made == 0 && outcome.changed == 0 && outcome.removed == 0 && !outcome.asked && posts.empty());

    // Every game: the other two get theirs (the app's icon without a cover), each its own ID.
    registry.all = true;
    scan_reply = "{\"status\": 0, \"scan_deferred\": true}";
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.made == 2 && outcome.failed == 0 && outcome.deferred && registry.Tiles() == 3);
    const Entry b = *registry.Find("b.nup");
    const Entry c = *registry.Find("c.xci");
    assert(a.id != b.id && b.id != c.id && a.id != c.id);
    assert(b.folder == b.id + " - B The Sequel");
    assert(Read(paths.tiles_root + "/" + b.folder + "/sce_sys/icon0.png") == "app icon");
    assert(Read(paths.tiles_root + "/" + b.folder + "/sce_sys/param.json").find("B: The \\\"Sequel\\\"") != std::string::npos);
    scan_reply = "{}";

    // An ID the console already has a title of, or a folder is named after, is not given.
    {
        Registry other;
        const std::string first = NewId(paths, other, "new.nsp");
        assert(OwnId(first) && NewId(paths, other, "new.nsp") == first);
        assert(MakeFolder(paths.registered + "/" + first));
        const std::string second = NewId(paths, other, "new.nsp");
        assert(OwnId(second) && second != first);
        assert(MakeFolder(paths.tiles_root + "/" + second));
        const std::string third = NewId(paths, other, "new.nsp");
        assert(third != first && third != second);
        other.entries.push_back({"x", third, Choice::follow, {}, {}, {}, false});
        assert(NewId(paths, other, "new.nsp") != third);
        assert(rmdir((paths.tiles_root + "/" + second).c_str()) == 0);
    }

    // The game's name changes: the tile keeps its folder and ID, is taken off the home screen
    // and found again as it is now. Its path changes: written again, nothing to unregister.
    posts.clear();
    games[2].name = "C Deluxe";
    games[0].rom = "/usb/A Game.nsp";
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.changed == 2 && outcome.made == 0 && outcome.removed == 0);
    assert(registry.Find("c.xci")->folder == c.folder && registry.Find("c.xci")->id == c.id);
    assert(Read(paths.tiles_root + "/" + c.folder + "/sce_sys/param.json").find("\"titleName\": \"C Deluxe\"") != std::string::npos);
    assert(Read(tile_a + "/forward.txt").find("rom=/usb/A Game.nsp\n") == 0);
    assert(posts.size() == 2 && posts[0].first == "/api/v1/games/uninstall" &&
           posts[0].second == "{\"title_id\":\"" + c.id + "\"}" && posts[1].first == "/api/v1/scan");
    assert(!registry.Find("c.xci")->unregister);

    // An update of the app brings a new forwarder: every tile gets it, none is unregistered.
    posts.clear();
    Put(paths.forwarder + "/eboot.bin", "forwarder two");
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.changed == 3 && Read(tile_a + "/eboot.bin") == "forwarder two");
    assert(posts.size() == 1 && posts[0].first == "/api/v1/scan");

    // One game not wanted, by its own choice: its tile is to go, the choice stays. ShadowMountPlus
    // does not answer: it is asked again the next time, and the folder stays until it has said yes.
    posts.clear();
    answer = -1;
    registry.Find("b.nup")->choice = Choice::never;
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.removed == 1 && outcome.asked && !outcome.answered && registry.Tiles() == 2);
    const std::string tile_b = paths.tiles_root + "/" + b.folder;
    assert(TileThere(paths, b.folder) && registry.Find("b.nup")->unregister && registry.Find("b.nup")->removing &&
           registry.Find("b.nup")->id == b.id);
    assert(posts.size() == 1);
    assert(Save(paths.registry, registry));
    registry = Load(paths.registry);
    assert(registry.all && registry.Find("b.nup")->unregister && registry.Find("b.nup")->removing &&
           registry.Find("b.nup")->choice == Choice::never);
    posts.clear();
    answer = 409; // busy: still waiting
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.asked && outcome.answered && registry.Find("b.nup")->unregister && TileThere(paths, b.folder));
    // Wanted again before it was taken off: nothing is asked, made or written.
    posts.clear();
    registry.Find("b.nup")->choice = Choice::add;
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(!outcome.asked && posts.empty() && outcome.made == 0 && outcome.changed == 0 && TileThere(paths, b.folder));
    assert(!registry.Find("b.nup")->unregister && !registry.Find("b.nup")->removing && registry.Tiles() == 3);
    registry.Find("b.nup")->choice = Choice::never;
    answer = 404; // it has no such title: done, and now the folder goes
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.removed == 1 && outcome.failed == 0 && !registry.Find("b.nup")->unregister &&
           !registry.Find("b.nup")->removing && !Exists(tile_b) && registry.Tiles() == 2);
    answer = 200;
    posts.clear();
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(!outcome.asked && posts.empty());

    // A game leaves the library. A list that was not read in full takes nothing away; a full one
    // takes its tile, and forgets a game that has no choice of its own.
    games.pop_back();
    outcome = Sync(paths, registry, games, false, icon, post);
    assert(outcome.removed == 0 && registry.Tiles() == 2);
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.removed == 1 && registry.Tiles() == 1 && !Exists(paths.tiles_root + "/" + c.folder));
    assert(registry.Find("c.xci") == nullptr && registry.Find("b.nup") != nullptr);
    assert(posts.size() == 2 && posts[0].second == "{\"title_id\":\"" + c.id + "\"}");

    // Every game off again: the tile of the game chosen by itself stays.
    registry.all = false;
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.removed == 0 && registry.Tiles() == 1 && TileThere(paths, a.folder));

    // A folder that is not a tile's is never touched: not removed, not written into.
    {
        const std::string foreign = paths.tiles_root + "/PPSA96500 - Somebody";
        assert(MakeFolder(foreign) && MakeFolder(foreign + "/sce_sys"));
        Put(foreign + "/eboot.bin", "theirs");
        Put(foreign + "/sce_sys/param.json", "{}");
        assert(!RemoveTile(paths, "PPSA96500 - Somebody") && Read(foreign + "/eboot.bin") == "theirs");
        assert(!WriteTile(paths, "PPSA96500 - Somebody", "PPSA96500", games[0], icon) && Read(foreign + "/eboot.bin") == "theirs");
        assert(!RemoveTile(paths, "PPSA73648 - EglantinePS5") && !RemoveTile(paths, "../app"));
    }

    // A tile whose files were deleted by hand is made again.
    assert(std::remove((tile_a + "/eboot.bin").c_str()) == 0);
    outcome = Sync(paths, registry, games, true, icon, post);
    assert(outcome.changed == 1 && TileThere(paths, a.folder));

    // The list survives lines that are not its own.
    Put(paths.registry, "all=1\ntile\tPPSA73648\t+\t0\t\t\t\tapp.nsp\ntile\tPPSA96001\t+\t0\tl\tf\tPPSA96002 - X\tx.nsp\n"
                        "tile\tPPSA96003\tx\t1\t\t\t\ty.nsp\r\ngarbage\n");
    registry = Load(paths.registry);
    assert(registry.all && registry.entries.size() == 1 && registry.entries[0].file == "y.nsp" &&
           registry.entries[0].choice == Choice::never && registry.entries[0].unregister);

    // The tiles ShadowMountPlus would not take off go to the helper: their IDs into a file it reads.
    {
        Paths handing = paths;
        handing.pending = root + "/pending.txt";
        handing.loader_port = 1; // nobody listens: the file is written all the same
        handing.api_port = 12345;
        Registry waiting;
        HandPending(handing, waiting);
        assert(!Exists(handing.pending));
        waiting.entries.push_back({"y.nsp", "PPSA96003", Choice::never, {}, {}, {}, true});
        waiting.entries.push_back({"z.nsp", "PPSA96004", Choice::follow, {}, {}, {}, false});
        HandPending(handing, waiting);
        assert(Read(handing.pending) == "port=12345\nPPSA96003\n");
    }

    // ShadowMountPlus's port, from its settings file.
    assert(ApiPort(root + "/none.ini") == 10101);
    Put(root + "/smp.ini", "[config]\nversion = 2\n[api]\n# port = 1\nport = 12345\n[scan]\nport = 7\n");
    assert(ApiPort(root + "/smp.ini") == 12345);
    Put(root + "/smp.ini", "[api]\nenabled = off\n");
    assert(ApiPort(root + "/smp.ini") == 0);
    Put(root + "/smp.ini", "api_port=4444\napi_enabled=1\n");
    assert(ApiPort(root + "/smp.ini") == 4444);
    assert(HttpPost(1, "/api/v1/scan", "{}", nullptr, 1) == -1);

    paths.registry = root + "/home-tiles.txt";
    Backgrounds(paths, icon, root);

    assert(traced > 20);
    std::puts("home tiles PASS");
    return 0;
}
