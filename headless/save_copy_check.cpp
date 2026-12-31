// SPDX-License-Identifier: GPL-3.0-or-later
// Another emulator's saves copied once (save_copy.h), on the PC, in a made-up folder.
#include <algorithm>
#include <cstdio>
#include "save_copy.h"
using namespace Eden::SaveCopy;
static int failed;
static void Is(const char* what, bool ok) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }
static void Put(const fs::path& path, const std::string& text) { fs::create_directories(path.parent_path()); std::ofstream(path, std::ios::binary) << text; }
static std::string Get(const fs::path& path) { std::ifstream in(path, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
int main() {
    const fs::path work = fs::temp_directory_path() / "save-copy-check", old = work / "prosperoeden", own = work / "Tengu", user = own / "user";
    fs::remove_all(work);
    const std::string space = "user/nand/user/save/0000000000000000/", settings = (own / "config/eglantineps5.json").string(), request = (own / "config/copy-saves-from.txt").string();
    Put(old / (space + "AAAA/0100/progress.sav"), "one"), Put(old / (space + "BBBB/0100/progress.sav"), "two"), Put(old / (space + "BBBB/0200/deep/x.bin"), "three");
    fs::create_directories(old / (space + "AAAA/0300"));
    Put(old / "user/nand/system/save/8000000000000010/su/avators/profiles.dat", "their profiles");
    Put(old / "config/notes.json", "{broken"), Put(old / "config/prosperoeden.json", R"({"video":1,"profiles":{"current":"BBBB","users":{"7":"BBBB"}}})");
    Put(user / "nand/system/save/8000000000000010/su/avators/profiles.dat", "own, new"), Put(settings, R"({"version":1,"look":"x","profiles":{"current":"CCCC"}})");
    fs::create_directories(user / "nand/user/save/0000000000000000/CCCC/0100");
    Is("two games have saves; an empty folder is none", Games(old / "user") == 2 && Games(user) == 0);
    Result result;
    std::string folder;
    Is("nothing asked: nothing done", !Run(request, user, settings, &result, &folder));
    Is("asked", Ask(request, old.string() + "/") && Asked(request) == old.string());
    Is("copied", Run(request, user, settings, &result, &folder) && result.error.empty() && result.games == 2);
    Is("everybody's saves are there", Get(own / (space + "AAAA/0100/progress.sav")) == "one" && Get(own / (space + "BBBB/0100/progress.sav")) == "two" && Get(own / (space + "BBBB/0200/deep/x.bin")) == "three");
    Is("with their profiles", Get(user / "nand/system/save/8000000000000010/su/avators/profiles.dat") == "their profiles");
    const auto whole = Eden::Settings::LoadWhole(settings);
    Is("and who plays as whom; the other settings stay", whole["profiles"]["users"]["7"] == "BBBB" && whole["look"] == "x" && !whole.contains("video"));
    Is("the other folder is as it was", Get(old / (space + "AAAA/0100/progress.sav")) == "one" && Games(old / "user") == 2);
    Is("once only", !fs::exists(request) && !Run(request, user, settings, &result, &folder));
    Put(own / (space + "AAAA/0100/progress.sav"), "played on");
    (void)Ask(request, old.string());
    Is("never over saves", Run(request, user, settings, &result, &folder) && !result.error.empty() && Get(own / (space + "AAAA/0100/progress.sav")) == "played on");
    Is("not from itself", !Copy(own, user, settings).error.empty());
    fs::remove_all(user / "nand/user/save");
    Is("a folder without saves", !Copy(work / "none", user, settings).error.empty());
    {
        // Mariachii: player 1 and player 3 have saves, player 2 has none.
        const fs::path other = work / "mariachii", mine = work / "new/user";
        const std::string own_settings = (work / "new/config/eglantineps5.json").string();
        fs::create_directories(work / "new/config");
        Put(other / "save/0100000000010000/a.bin", "p1"), Put(other / "save/notes/readme.txt", "no title"), Put(other / "profiles/2/x.txt", "none");
        Put(other / "profiles/3/save/0100000000010000/a.bin", "p3"), Put(other / "profiles/3/save/0400C3F00006E000/b/c.bin", "p3 too");
        Is("Mariachii: its games are counted", GamesIn(other) == 2 && GamesIn(old) == 2);
        const Result done = Copy(other, mine, own_settings);
        const auto profiles = Eden::Profiles::Read((mine / kProfiles / "su/avators/profiles.dat").string());
        Is("Mariachii: copied, a profile for each player", done.error.empty() && done.games == 2 && profiles.size() == 2);
        const fs::path saves = mine / kSaves / "0000000000000000";
        Is("Mariachii: each has their own", profiles.size() == 2 && Get(saves / profiles[0].Key() / "0100000000010000/a.bin") == "p1" &&
            Get(saves / profiles[1].Key() / "0100000000010000/a.bin") == "p3" && Get(saves / profiles[1].Key() / "0400C3F00006E000/b/c.bin") == "p3 too");
        Is("Mariachii: only games", !fs::exists(saves / (profiles.empty() ? "x" : profiles[0].Key()) / "notes") && Get(other / "save/0100000000010000/a.bin") == "p1");
    }
    fs::remove_all(user / "nand/user");
    Put(user / "nand/user", "a file is in the way");
    { // What the guide was told goes on to the players who came along (found on the console: it began all over again).
        const std::string one(32, 'A'), two(32, 'B'), file = (work / "handed/config/eglantineps5.json").string(), ask = (work / "handed/config/ask.txt").string();
        const fs::path other = work / "their", mine = work / "handed/user";
        Put(other / ("user/nand/user/save/0000000000000000/" + two + "/0100/a.sav"), "x");
        Put(other / "config/their.json", R"({"profiles":{"current":")" + two + R"(","first":")" + one + R"(","users":{"7":")" + two + R"("}},"launcher":{"introduced":[]}})");
        Put(file, R"({"version":1,"app":{"update_channel":"beta"},"launcher":{"introduced":["features"]},"audio":{"volume":40}})");
        Is("settings: asked", Ask(ask, other.string()) && Run(ask, mine, file, &result, &folder) && result.error.empty());
        const auto now = Eden::Settings::LoadWhole(file);
        const std::string at = Eden::Settings::ProfileAt(now);
        Is("settings: the player who came along plays", at == "/profile_settings/" + two);
        const auto own = now.value(Eden::Settings::Json::json_pointer(at), Eden::Settings::Json::object());
        Is("settings: theirs are what the guide was told", own.contains("launcher") && own["launcher"]["introduced"][0] == "features" && own["audio"]["volume"] == 40);
        Is("settings: what is everybody's stays everybody's", !own.contains("app") && !own.contains("profiles") && now["app"]["update_channel"] == "beta");
    }
    Is("a failure leaves the profiles alone", !Copy(old, user, settings).error.empty() && Get(user / "nand/system/save/8000000000000010/su/avators/profiles.dat") == "their profiles" && !fs::exists(user / "nand/system/save/8000000000000010.copying"));
    fs::remove_all(work);
    std::printf(failed ? "FAILED: %d\n" : "PASS\n", failed);
    return failed != 0;
}
