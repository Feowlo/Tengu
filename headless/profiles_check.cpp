// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of the player profiles (profiles.h): Eden's profile file read and written in its own
// layout, the choice kept in the settings file, a console that had one user before profiles could
// be chosen, and each profile's own recently played games.
#include "play_time.h"
#include "profiles.h"
#include "save_guard.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

int main() {
    using namespace Eden::Profiles;
    char folder[] = "/tmp/eden-profiles-XXXXXX";
    assert(mkdtemp(folder));
    const std::string file = std::string(folder) + "/nand/avators/profiles.dat";
    const std::string settings = std::string(folder) + "/eglantineps5.json";

    // A console that has run games already: the file Eden wrote, with one user called "Eden", its
    // icon data, and a hole before a second entry (Eden skips empty entries).
    std::array<char, kFileBytes> raw{};
    const auto entry = [&](std::size_t index) { return raw.data() + kHeaderBytes + index * kEntryBytes; };
    for (int i = 0; i < 16; ++i) entry(0)[i] = entry(0)[16 + i] = static_cast<char>(0x10 + i);
    std::memcpy(entry(0) + 32, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    std::memcpy(entry(0) + 40, "Eden", 4);
    entry(0)[40 + kNameBytes + 4] = 0x5A; // somewhere in the user's other data
    for (int i = 0; i < 16; ++i) entry(2)[i] = entry(2)[16 + i] = static_cast<char>(0xA0 + i);
    std::memcpy(entry(2) + 40, "Second", 6);
    std::filesystem::create_directories(std::filesystem::path(file).parent_path());
    { std::ofstream(file, std::ios::binary).write(raw.data(), raw.size()); }

    std::vector<Profile> profiles = Read(file);
    assert(profiles.size() == 2 && profiles[0].name == "Eden" && profiles[1].name == "Second");
    // The ID as the save folders spell it: the upper half first.
    assert(profiles[0].Key() == "1F1E1D1C1B1A19181716151413121110");

    // Written back, the first entry is byte for byte what Eden wrote; the list is closed up.
    assert(Write(profiles, file));
    std::array<char, kFileBytes> again{};
    { std::ifstream(file, std::ios::binary).read(again.data(), again.size()); }
    assert(std::memcmp(again.data(), raw.data(), kHeaderBytes + kEntryBytes) == 0);
    assert(std::memcmp(again.data() + kHeaderBytes + kEntryBytes, entry(2), kEntryBytes) == 0);
    assert(Read(file).size() == 2);

    // Someone who used the version before profiles: a settings file as that version wrote it,
    // with everything it could hold (Settings, a game's own values, its mods and cheats, the
    // games played, the game files folder). The first start with profiles changes none of it:
    // the user that was there becomes the first profile, and every value reads as before.
    const char* const before = R"({
      "version": 1,
      "game_files": "/mnt/usb0/eden",
      "video": {"renderer": "opengl", "resolution": "2x", "upscaling_filter": "fsr", "fps_overlay": false},
      "audio": {"volume": 55, "mute": true, "menu_volume": 30},
      "controls": {"vibration": false, "mapping": {"a": "cross", "b": "circle"}},
      "performance": {"fast_gpu": true},
      "diagnostics": {"detailed_logging": true},
      "games": {"0100000000001000": {"console_mode": "handheld", "volume": 80, "mods_off": ["Big Head"],
                                     "cheats_on": ["Trainer#Infinite"], "mods": false}},
      "library": {"last_game": "First.nsp", "recent": ["First.nsp", "Second.nsp"]}
    })";
    { std::ofstream(settings) << before; }
    const uint64_t title = 0x0100000000001000ull;
    const Eden::Preferences old_preferences = Eden::LoadPreferences(settings);
    const Eden::GameSettings old_game = Eden::LoadGameSettings(title, settings);
    assert(old_preferences.volume == 55 && old_preferences.mute && !Eden::LoadGameDocked(title, settings));

    State state = Resolve(-1, file, settings);
    assert(state.profiles.size() == 2 && state.current == 0);
    assert(CurrentIndex(file, settings) == 0);
    // The file gained the profiles' own entry and nothing else moved or changed.
    Eden::Settings::Json after = Eden::Settings::LoadWhole(settings);
    assert(after["profiles"]["current"] == profiles[0].Key() && after["profiles"]["first"] == profiles[0].Key());
    after.erase("profiles");
    assert(after == Eden::Settings::Json::parse(before));
    // And every reader gives what it gave before.
    const Eden::Preferences new_preferences = Eden::LoadPreferences(settings);
    assert(new_preferences.volume == 55 && new_preferences.mute && new_preferences.menu_volume == old_preferences.menu_volume);
    assert(new_preferences.backend == Eden::GraphicsBackend::OpenGL && !new_preferences.vibration);
    // A file from before the vibration strength existed plays at full strength.
    assert(old_preferences.vibration_strength == 100 && new_preferences.vibration_strength == 100);
    // One from before the menu's rumble has it at its default, with the games' vibration off.
    assert(old_preferences.menu_rumble == 2 && new_preferences.menu_rumble == 2);
    assert(new_preferences.resolution == old_preferences.resolution &&
           new_preferences.upscaling_filter == old_preferences.upscaling_filter && !new_preferences.hud);
    assert(new_preferences.mapping == old_preferences.mapping && new_preferences.mapping != Eden::kDefaultMapping);
    assert(new_preferences.detailed_logging && new_preferences.detailed_logging == old_preferences.detailed_logging);
    assert(!Eden::LoadGameDocked(title, settings) && Eden::LoadGameSettings(title, settings).volume == old_game.volume);
    assert(Eden::LoadDisabledMods(title, settings) == std::vector<std::string>{"Big Head"});
    assert(Eden::LoadChosenCheats(title, settings) == std::vector<std::string>{"Trainer#Infinite"});
    assert(!Eden::LoadModsEnabled(title, settings) && Eden::LoadPerformance(title, settings).fast_gpu);
    assert(Eden::LoadLastGame(settings) == "First.nsp");
    assert((Eden::LoadRecentGames(settings) == std::vector<std::string>{"First.nsp", "Second.nsp"}));
    assert(Eden::LoadSavedAssetsDir(settings) == "/mnt/usb0/eden");
    // Its save data is where it was too: the first profile's ID is the user's that Eden had.
    assert(state.profiles[0].Key() == "1F1E1D1C1B1A19181716151413121110" && state.profiles[0].name == "Eden");
    // A second start changes nothing more.
    const std::string settled = Eden::Settings::LoadWhole(settings).dump();
    (void)Resolve(-1, file, settings);
    assert(Eden::Settings::LoadWhole(settings).dump() == settled);
    // The rest of this check plays with one game on the list.
    assert(Eden::SaveRecentGame("First.nsp", settings));
    {
        Eden::Settings::Json trimmed = Eden::Settings::LoadWhole(settings);
        trimmed["library"]["recent"] = {"First.nsp"};
        assert(Eden::Settings::WriteWhole(trimmed, settings));
    }

    // A new profile: its own ID, its own recently played games, and nothing of the first one's.
    profiles.push_back(Make(FreeName(profiles)));
    assert(profiles[2].name == "User 3" && profiles[2].Valid() && profiles[2].Key() != profiles[0].Key());
    assert(Write(profiles, file));
    assert(Choose(profiles[2], 7, settings));
    assert(CurrentIndex(file, settings) == 2);
    assert(Eden::LoadLastGame(settings).empty() && Eden::LoadRecentGames(settings).empty());
    assert(Eden::SaveLastGame("Other.nsp", settings) && Eden::SaveRecentGame("Other.nsp", settings));
    assert(Eden::LoadLastGame(settings) == "Other.nsp");
    // Back to the first: what it played is as it was.
    assert(Choose(profiles[0], 3, settings));
    assert(Eden::LoadLastGame(settings) == "First.nsp");
    assert(Eden::LoadRecentGames(settings) == std::vector<std::string>{"First.nsp"});

    // Settings are each profile's own: the ones under Settings and each game's. A new profile
    // starts with those of the one that made it, and what one changes the other never sees.
    Eden::Preferences picture = Eden::LoadPreferences(settings);
    picture.volume = 40;
    assert(Eden::SavePreferences(picture, settings));               // the first profile's
    assert(Eden::SaveGameDocked(0x0100000000001000ull, false, settings));
    assert(Seed(profiles[2], settings) && Choose(profiles[2], 7, settings));  // made while the first plays
    assert(Eden::LoadPreferences(settings).volume == 40);           // started from the first one's
    assert(!Eden::LoadGameDocked(0x0100000000001000ull, settings));
    assert(Eden::LoadLastGame(settings).empty());                   // but not its games played
    picture.volume = 85;
    assert(Eden::SavePreferences(picture, settings));
    assert(Eden::SaveGameDocked(0x0100000000001000ull, true, settings));
    assert(Eden::SaveLastGame("Other.nsp", settings));
    assert(Eden::SaveAssetsDir("/mnt/usb0/games", settings));       // the console's, for everyone
    assert(Choose(profiles[0], 3, settings));
    assert(Eden::LoadPreferences(settings).volume == 40);
    assert(!Eden::LoadGameDocked(0x0100000000001000ull, settings));
    assert(Eden::LoadLastGame(settings) == "First.nsp");
    assert(Eden::LoadSavedAssetsDir(settings) == "/mnt/usb0/games");
    // The first profile's writes leave the other one's part alone.
    assert(Eden::SavePreferences(Eden::LoadPreferences(settings), settings));
    assert(Choose(profiles[2], 7, settings));
    assert(Eden::LoadPreferences(settings).volume == 85 && Eden::LoadGameDocked(0x0100000000001000ull, settings));
    assert(Choose(profiles[0], 3, settings));

    // The menu opens with the profile the PS5 user in front chose last, whoever played last.
    assert(Resolve(7, file, settings).current == 2);
    assert(Eden::LoadLastGame(settings) == "Other.nsp");
    assert(Resolve(3, file, settings).current == 0);
    assert(Resolve(99, file, settings).current == 0); // a user who never chose: the one chosen last

    // "Not in my games": by user, nobody by default, never oneself; it changes no other user's list and not the console's.
    {
        const std::string before = [&] { std::string bytes; (void)Eden::Settings::ReadFile(file, bytes); return bytes; }();
        const std::vector<bool> none(3, false);
        assert(profiles.size() == 3 && NotInGames(profiles, profiles[0].Key(), settings) == none);
        assert(SetNotInGames(profiles, 0, 2, true, settings) && SetNotInGames(profiles, 2, 1, true, settings));
        assert(!SetNotInGames(profiles, 0, 0, true, settings) && !SetNotInGames(profiles, 0, 9, true, settings));
        assert((NotInGames(profiles, profiles[0].Key(), settings) == std::vector<bool>{false, false, true}));
        assert((NotInGames(profiles, profiles[2].Key(), settings) == std::vector<bool>{false, true, false}));
        assert(NotInGames(profiles, profiles[1].Key(), settings) == none);
        // (Without the one left out, the places in the list are others.)
        assert((NotInGames({profiles[2], profiles[0]}, profiles[0].Key(), settings) == std::vector<bool>{true, false}));
        assert(SetNotInGames(profiles, 0, 2, false, settings) && NotInGames(profiles, profiles[0].Key(), settings) == none);
        assert(!Eden::Settings::LoadWhole(settings)["profiles"]["not_in_games"].contains(profiles[0].Key()));
        std::string after;
        assert(Eden::Settings::ReadFile(file, after) && after == before);
        auto odd = Eden::Settings::LoadWhole(settings); // a file somebody wrote by hand
        odd["profiles"]["not_in_games"][profiles[1].Key()] = {1, "nobody", profiles[1].Key()};
        odd["profiles"]["not_in_games"][profiles[0].Key()] = "text";
        assert(Eden::Settings::WriteWhole(odd, settings));
        assert(NotInGames(profiles, profiles[1].Key(), settings) == none && NotInGames(profiles, profiles[0].Key(), settings) == none);
    }

    // A profile taken off the list takes its settings with it.
    assert(Forget(profiles[2], settings));
    assert(!Eden::Settings::LoadWhole(settings)["profile_settings"].contains(profiles[2].Key()));
    assert(!Eden::Settings::LoadWhole(settings)["profiles"]["not_in_games"].contains(profiles[2].Key()));
    // A profile taken off the list: the choice falls back to the first, the rest keep their place.
    profiles.erase(profiles.begin());
    assert(Write(profiles, file));
    state = Resolve(3, file, settings);
    assert(state.profiles.size() == 2 && state.current == 0 && state.profiles[0].name == "Second");

    // Names: cut at a whole character, never longer than the file's 31 bytes.
    assert(FitName("Marina").size() == 6);
    const std::string cut = FitName(std::string(29, 'a') + "\xC3\xA9\xC3\xA9");
    assert(cut.size() == 31 && cut.back() == '\xA9');
    assert(FitName(std::string(30, 'a') + "\xC3\xA9").size() == 30);
    // Nine profiles, an empty name and an empty list are refused, and the file stays.
    std::vector<Profile> many(9, Make("x"));
    assert(!Write(many, file) && !Write({}, file) && Read(file).size() == 2);

    // No file at all (no game has run yet): one profile is made, and it is the first.
    const std::string fresh = std::string(folder) + "/fresh/profiles.dat";
    const std::string fresh_settings = std::string(folder) + "/fresh.json";
    state = Resolve(-1, fresh, fresh_settings);
    assert(state.profiles.size() == 1 && state.profiles[0].name == "User 1" && Read(fresh).size() == 1);

    // ---- typed names ----
    {
        std::vector<Profile> people{Make("Alex"), Make("Mia"), Make("Player 1")};
        assert(SetName(people, 1, "  Mia the 2nd \n") == Named::typed && people[1].name == "Mia the 2nd");
        assert(SetName(people, 1, "Alex") == Named::numbered && people[1].name == "Alex 2");
        assert(SetName(people, 2, "Alex") == Named::numbered && people[2].name == "Alex 3");
        assert(SetName(people, 1, "Alex 2") == Named::typed);        // its own name again
        assert(SetName(people, 1, " \t ") == Named::empty && people[1].name == "Alex 2");
        // Too long: cut at a whole character; and with a number, which has to fit as well.
        const std::string marks = [] { std::string text; for (int i = 0; i < 20; ++i) text += "\xC3\xA9"; return text; }();
        assert(SetName(people, 0, marks) == Named::cut && people[0].name == marks.substr(0, 30));
        assert(SetName(people, 1, marks) == Named::numbered && people[1].name == marks.substr(0, 28) + " 2");
        assert(people[1].name.size() <= 31);
        const std::string typed = std::string(folder) + "/typed.dat";
        assert(Write(people, typed) && Read(typed)[1].name == people[1].name && Read(typed)[1].id == people[1].id);
    }

    // ---- a PS5 user who starts the app ----
    {
        const std::string old_file = std::string(folder) + "/old/profiles.dat", old_settings = std::string(folder) + "/old.json";
        // The files of a version before this: Eden's one user, everything saved is that user's.
        std::filesystem::create_directories(std::filesystem::path(old_file).parent_path());
        { std::array<char, kFileBytes> one = raw; std::fill_n(one.data() + kHeaderBytes + kEntryBytes, 7 * kEntryBytes, char{}); std::ofstream(old_file, std::ios::binary).write(one.data(), one.size()); }
        { std::ofstream(old_settings) << before; }
        const auto bytes = [](const std::string& path) { std::string text; assert(Eden::Settings::ReadFile(path, text)); return text; };
        const std::string untouched = bytes(old_file);
        // The very first PS5 user keeps the profile that was there, whatever it is called.
        assert(Arrive(5, "Alex", old_file, old_settings) == Arrival::first);
        assert(bytes(old_file) == untouched);
        Eden::Settings::Json kept = Eden::Settings::LoadWhole(old_settings);
        const std::string owner = kept["profiles"]["first"];
        assert(owner == "1F1E1D1C1B1A19181716151413121110" && kept["profiles"]["users"]["5"] == owner);
        kept.erase("profiles");
        assert(kept == Eden::Settings::Json::parse(before));
        assert(Arrive(5, "Alex", old_file, old_settings) == Arrival::known && bytes(old_file) == untouched);
        // Another one gets a profile with their name, and nothing of the first one's.
        assert(Arrive(8, "Mia", old_file, old_settings) == Arrival::made);
        state = Resolve(8, old_file, old_settings);
        assert(state.profiles.size() == 2 && state.current == 1 && state.profiles[1].name == "Mia");
        assert(bytes(old_file).substr(0, kHeaderBytes + kEntryBytes) == untouched.substr(0, kHeaderBytes + kEntryBytes));
        assert(Eden::LoadLastGame(old_settings).empty() && Eden::LoadPreferences(old_settings).volume == 55);
        assert(Arrive(8, "Mia", old_file, old_settings) == Arrival::known);
        // Back to the first: everything as it was, the file's top level included.
        assert(Resolve(5, old_file, old_settings).current == 0 && Eden::LoadLastGame(old_settings) == "First.nsp");
        kept = Eden::Settings::LoadWhole(old_settings);
        for (const char* own : {"profiles", "profile_settings"}) kept.erase(own);
        assert(kept == Eden::Settings::Json::parse(before));
        // Without a PS5 user (not known): as before, nobody is made.
        assert(Arrive(-1, "", old_file, old_settings) == Arrival::known && Read(old_file).size() == 2);
        // A profile that somebody made for a third user, by their name, is that user's.
        auto list = Read(old_file);
        list.push_back(Make("Noa"));
        assert(Write(list, old_file));
        assert(Arrive(9, "Noa", old_file, old_settings) == Arrival::linked && Read(old_file).size() == 3);
        assert(Resolve(9, old_file, old_settings).current == 2);
        // A name another PS5 user's profile has, and none at all.
        assert(Arrive(10, "Mia", old_file, old_settings) == Arrival::made && Read(old_file).back().name == "Mia 2");
        assert(Arrive(11, "", old_file, old_settings) == Arrival::made && Read(old_file).back().name.starts_with("User "));
        // One whose profile was taken off the list is not new: no profile comes back by itself.
        list = Read(old_file);
        list.pop_back();
        assert(Write(list, old_file) && Arrive(11, "", old_file, old_settings) == Arrival::known && Read(old_file).size() == 4);
        // Eight are taken: the one chosen last, as before; and one's own again once there is room.
        while (list.size() < kMax) list.push_back(Make(FreeName(list)));
        assert(Write(list, old_file) && Choose(list[0], 5, old_settings));
        assert(Arrive(12, "Lea", old_file, old_settings) == Arrival::full && Read(old_file).size() == kMax);
        assert(Resolve(12, old_file, old_settings).current == 0);
        list.pop_back();
        assert(Write(list, old_file) && Arrive(12, "Lea", old_file, old_settings) == Arrival::made);
        assert(Resolve(12, old_file, old_settings).current == 7 && Read(old_file)[7].name == "Lea");

        // ---- play time: the file from before is the first profile's, everybody else starts at none ----
        namespace PT = Eden::PlayTime;
        const std::string config = std::string(folder) + "/play";
        std::filesystem::create_directories(config);
        const std::string counted = "PT1\n0100A00000001000 43200 1797000000 12\n0100B00000002000 60 1796000000 1\n";
        { std::ofstream(config + "/play-time.txt") << counted; }
        const auto files = [&] { return PT::FilesOf(config, Eden::Settings::OwnProfile(old_settings)); };
        constexpr std::uint64_t game_a = 0x0100A00000001000ull, game_c = 0x0100C00000003000ull;
        assert(Resolve(5, old_file, old_settings).current == 0 && files().times == config + "/play-time.txt");
        auto times = PT::Load(files().times);
        assert(times.size() == 2 && (*PT::Find(times, game_a) == PT::Entry{game_a, 43200, 1797000000, 12}));
        // Another profile has a file of its own: nothing of the first one's in it, nor the other way.
        const auto others = Resolve(8, old_file, old_settings);
        assert(others.current == 1 && files().times == config + "/play-time/" + others.profiles[1].Key() + ".txt");
        assert(PT::Load(files().times).empty());
        assert(PT::Add(files().times, game_a, 100, 1797000500, 1));
        assert(PT::Load(files().times).size() == 1 && PT::Load(files().times)[0].seconds == 100);
        assert(bytes(config + "/play-time.txt") == counted);
        // Its session ended unseen, and the first profile opens the app: the time is still its own. A
        // marker of the version before is the first one's.
        assert(PT::WriteWhole(files().marker, PT::FormatMarker({game_c, 1797001000, 0, 1797001300})));
        const std::string second = files().times, second_marker = files().marker;
        assert(PT::WriteWhole(config + "/play-session.txt", PT::FormatMarker({game_a, 1797002000, 0, 1797002100})));
        assert(Resolve(5, old_file, old_settings).current == 0);
        PT::RecoverAll(config);
        assert(!std::filesystem::exists(second_marker) && !std::filesystem::exists(config + "/play-session.txt"));
        times = PT::Load(second);
        assert(times.size() == 2 && PT::Find(times, game_c)->seconds == 300 && PT::Find(times, game_a)->seconds == 100);
        times = PT::Load(files().times);
        assert(times.size() == 2 && PT::Find(times, game_a)->seconds == 43300 && PT::Find(times, game_a)->sessions == 13);
        PT::RecoverAll(config);
        assert(PT::Load(second) != times && PT::Find(PT::Load(second), game_c)->sessions == 1);

        // Several profiles of an older version, of which one PS5 user had chosen: all stay.
        const std::string two_file = std::string(folder) + "/two/profiles.dat", two_settings = std::string(folder) + "/two.json";
        const std::vector<Profile> two{Make("Eden"), Make("Kids")};
        assert(Write(two, two_file) && Choose(two[0], 5, two_settings) && Choose(two[1], 6, two_settings));
        assert(Arrive(7, "Tom", two_file, two_settings) == Arrival::made);
        list = Read(two_file);
        assert(list.size() == 3 && list[0].id == two[0].id && list[1].id == two[1].id && list[1].name == "Kids");
        assert(Resolve(6, two_file, two_settings).current == 1 && Resolve(5, two_file, two_settings).current == 0);

        // ---- the character's name, and the picture ----
        assert(LoadCharacter(two[0].Key(), two_settings).name.empty() && LoadCharacter(two[1].Key(), two_settings).id.empty());
        assert(SaveCharacter(two[0].Key(), {"vesper", " Nox "}, two_settings));
        assert(SaveCharacter(two[1].Key(), {"", "Kit"}, two_settings));
        assert(LoadCharacter(two[0].Key(), two_settings).name == "Nox" && LoadCharacter(two[1].Key(), two_settings).name == "Kit");
        assert(Eden::Settings::LoadWhole(two_settings)["character"]["name"] == "Nox");
        assert(Resolve(5, two_file, two_settings).current == 0);
        assert(Eden::SavePreferences(Eden::LoadPreferences(two_settings), two_settings));
        assert(LoadCharacter(two[0].Key(), two_settings).id == "vesper" && LoadCharacter(two[1].Key(), two_settings).name == "Kit");
        const Profile newer = Make("Newer");
        assert(Seed(newer, two_settings) && LoadCharacter(newer.Key(), two_settings).name.empty());

        const std::string characters = std::string(folder) + "/characters";
        for (const char* id : {"vesper", "abel"}) {
            std::filesystem::create_directories(characters + "/" + id);
            std::ofstream(characters + "/" + id + "/profile.jpg") << "picture of " << id;
        }
        { std::ofstream(characters + "/LICENSE.md") << "text"; }
        const std::string mine = PictureFile(two[1], two_file);
        assert(std::filesystem::path(mine).filename().string().size() == 36 + 4 && !std::filesystem::exists(mine));
        assert(std::filesystem::path(PictureFile(profiles[0], two_file)).filename() == "a0a1a2a3-a4a5-a6a7-a8a9-aaabacadaeaf.jpg");
        Pictures pictures = LoadPictures(two[1], characters, two_file, two_settings);
        assert(pictures.files.size() == 3 && pictures.chosen == 0 && !pictures.own);
        assert(pictures.files[0] == characters + "/vesper/profile.jpg" && pictures.files[1] == pictures.files[0] &&
               pictures.files[2] == characters + "/abel/profile.jpg");
        assert(ChoosePicture(two[1], 2, characters, two_file, two_settings) && bytes(mine) == "picture of abel");
        assert(LoadPictures(two[1], characters, two_file, two_settings).chosen == 2);
        assert(ChoosePicture(two[1], 0, characters, two_file, two_settings) && !std::filesystem::exists(mine));
        // One that a game wrote is never lost: it waits while another is chosen.
        { std::ofstream(mine) << "a game's"; }
        pictures = LoadPictures(two[1], characters, two_file, two_settings);
        assert(pictures.own && pictures.chosen == 3 && pictures.files[3] == mine);
        assert(ChoosePicture(two[1], 1, characters, two_file, two_settings) && bytes(mine) == "picture of vesper");
        pictures = LoadPictures(two[1], characters, two_file, two_settings);
        assert(pictures.own && pictures.chosen == 1 && pictures.files.size() == 4 && bytes(pictures.files[3]) == "a game's");
        assert(ChoosePicture(two[1], 0, characters, two_file, two_settings) && !std::filesystem::exists(mine));
        assert(ChoosePicture(two[1], 3, characters, two_file, two_settings) && bytes(mine) == "a game's");
        assert(!ChoosePicture(two[1], 4, characters, two_file, two_settings));
        // A character drawn anew: who had the old picture gets the new one; a picture from elsewhere stays.
        { std::ofstream(characters + "/abel/replaced.txt") << "8d872fe88ab91a40"; }
        assert(LoadPictures(two[1], characters, two_file, two_settings).own && bytes(mine) == "a game's");
        { std::ofstream(mine) << "old abel"; }
        pictures = LoadPictures(two[1], characters, two_file, two_settings);
        assert(pictures.chosen == 2 && !pictures.own && bytes(mine) == "picture of abel");
    }

    std::filesystem::remove_all(folder);
    std::puts("Profiles: Eden's file read and written as it is, the first profile keeps what was there, "
              "each profile its own settings and recent games, the choice per PS5 user, removal and names, "
              "a new PS5 user's own profile, typed names, the character's name, the pictures, and each profile's own play time PASS");
    { // A list that is cut short or gone comes back from its copy, else from the save folders; the saves' owners keep their IDs.
        namespace fs = std::filesystem;
        const fs::path nand = fs::path(folder) / "again/nand";
        const std::string list = (nand / "system/save/8000000000000010/su/avators/profiles.dat").string(), own = std::string(folder) + "/again.json";
        const auto made = Resolve(-1, list, own);
        assert(made.profiles.size() == 1 && fs::exists(list + ".bak"));
        const std::string key = made.profiles[0].Key();
        fs::resize_file(list, 100);
        assert(Read(list).size() == 1 && Resolve(-1, list, own).profiles[0].Key() == key);
        fs::create_directories(nand / "user/save/0000000000000000" / key / "0100000000001234");
        fs::create_directories(nand / "user/save/0000000000000000/00000000000000000000000000000000/0100000000001234");
        fs::remove(list), fs::remove(list + ".bak");
        const auto found = Resolve(-1, list, own);
        assert(found.profiles.size() == 1 && found.profiles[0].Key() == key && Read(list)[0].Key() == key);

        // The settings: a damaged file is read from the copy of the last start, and an unreadable one is not written over.
        const std::string file2 = std::string(folder) + "/copy.json";
        assert(Eden::Settings::WriteFile(file2 + ".bak", "{\"a\": 1}") && Eden::Settings::WriteFile(file2, "{\"a\": 2, \"b"));
        assert(Eden::Settings::LoadWhole(file2).value("a", 0) == 1 && !Eden::Settings::unreadable);
        fs::remove(file2), fs::create_directories(file2); // (there, and no file: can't be read)
        assert(Eden::Settings::LoadWhole(file2).value("a", 0) == 1 && Eden::Settings::unreadable);
        assert(!Eden::Settings::WriteWhole({{"a", 3}}, own));
        assert(Eden::Settings::LoadWhole(own).is_object() && !Eden::Settings::unreadable);

        // The save at a game's start: copied whole, replaced at the next start, kept when there is nothing to copy.
        const fs::path save = nand / "user/save/x", copy = fs::path(folder) / "backup/x";
        assert(!Eden::SaveGuard::Keep(save, copy));
        fs::create_directories(save / "slot");
        std::ofstream(save / "slot/a.sav") << "one";
        assert(Eden::SaveGuard::Keep(save, copy) && fs::file_size(copy / "slot/a.sav") == 3);
        std::ofstream(save / "slot/a.sav") << "second";
        assert(Eden::SaveGuard::Keep(save, copy) && fs::file_size(copy / "slot/a.sav") == 6);
        std::ofstream(save / "slot/a.sav", std::ios::trunc);
        assert(!Eden::SaveGuard::Keep(save, copy) && fs::file_size(copy / "slot/a.sav") == 6);
        assert(!fs::exists(copy.string() + ".old") && !fs::exists(copy.string() + ".new"));
    }
    return 0;
}
