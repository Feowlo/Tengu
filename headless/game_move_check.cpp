// SPDX-License-Identifier: GPL-3.0-or-later
// Games moved from another emulator's folder (game_move.h), on the PC, in a made-up folder.
#include <cstdio>
#include <fstream>
#include <iterator>
#include "game_move.h"
using namespace Eden::GameMove;
static int failed;
static void Is(const char* what, bool ok) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }
static void Put(const fs::path& path, const std::string& text) { fs::create_directories(path.parent_path()); std::ofstream(path, std::ios::binary) << text; }
static std::string Get(const fs::path& path) { std::ifstream in(path, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
int main() {
    const fs::path work = fs::temp_directory_path() / "game-move-check", old = work / "old", own = work / "own";
    fs::remove_all(work);
    Put(old / "roms/A.nsp", "a"), Put(old / "roms/Extracted/exefs/main", "m"), Put(old / "roms/Same.xci", "theirs"), Put(old / "updates/A.nsp", "u"), Put(old / "mods/0100/x.pchtxt", "x");
    Put(old / "keys/prod.keys", "k"), Put(old / "user/save.bin", "s"), Put(own / "roms/Same.xci", "ours");
    Put(old / "mods-shared/1.tzs", "1"), Put(old / "mods-shared/2.tzs", "2"), Put(own / "mods-shared/2.tzs", "2");
    const Result r = Move(old, own);
    Is("what mods share comes along, uncounted", Get(own / "mods-shared/1.tzs") == "1" && Get(own / "mods-shared/2.tzs") == "2");
    Is("counted", r.moved == 4 && r.games == 2 && r.same_name == 1 && r.failed == 0 && r.other_drive == 0);
    Is("moved, not duplicated", Get(own / "roms/A.nsp") == "a" && !fs::exists(old / "roms/A.nsp") && Get(own / "roms/Extracted/exefs/main") == "m" && Get(own / "updates/A.nsp") == "u" && Get(own / "mods/0100/x.pchtxt") == "x");
    Is("nothing overwritten", Get(own / "roms/Same.xci") == "ours" && Get(old / "roms/Same.xci") == "theirs");
    Is("the rest stays", Get(old / "keys/prod.keys") == "k" && Get(old / "user/save.bin") == "s");
    Is("again: nothing left to move", Move(old, own).moved == 0);
    Is("from itself, from nowhere", Move(own, own).moved == 0 && Get(own / "roms/A.nsp") == "a" && Move(work / "none", own).moved == 0);
    fs::remove_all(work);
    std::printf(failed ? "FAILED: %d\n" : "PASS\n", failed);
    return failed != 0;
}
