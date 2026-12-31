// SPDX-License-Identifier: GPL-3.0-or-later
// Another emulator's keys and firmware copied once (files_copy.h), on the PC, in made-up folders.
#include <cstdio>
#include <fstream>
#include "files_copy.h"
using namespace Eden::FilesCopy;
static int failed;
static void Is(const char* what, bool ok) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }
static void Put(const fs::path& path, const std::string& text) { fs::create_directories(path.parent_path()); std::ofstream(path, std::ios::binary) << text; }
static std::string Get(const fs::path& path) { std::ifstream in(path, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
int main() {
    const fs::path work = fs::temp_directory_path() / "files-copy-check", old = work / "prosperoeden", own = work / "Tengu";
    fs::remove_all(work);
    const std::string request = (own / "config/copy-files-from.txt").string();
    Put(old / "keys/prod.keys", "their keys"), Put(old / "keys/title.keys", "their titles"), Put(old / "keys/notes.txt", "x");
    Put(old / "firmware/a.nca", "one"), Put(old / "firmware/b.nca/00", "two"), Put(old / "firmware/readme.txt", "x");
    fs::create_directories(own / "config"), fs::create_directories(own / "keys"), fs::create_directories(own / "firmware");
    Is("both are missing here", Look(old, own).keys && Look(old, own).firmware);
    Is("nothing from a folder without them", !Look(work / "none", own).Any() && !Copy(work / "none", own).error.empty());
    Is("not from itself", !Look(old, old).Any());
    Result result;
    std::string folder;
    Is("nothing asked: nothing done", !Run(request, own, &result, &folder) && !HasKeys(own));
    Put(own / "keys/title.keys", "own titles"), Put(own / "keys/prod.keys", "");
    Is("asked and copied", Eden::SaveCopy::Ask(request, old.string() + "/") && Run(request, own, &result, &folder) && result.error.empty() && result.copied.keys && result.copied.firmware);
    Is("the keys are there; an empty file was none", Get(own / "keys/prod.keys") == "their keys");
    Is("a file of the player's own stays", Get(own / "keys/title.keys") == "own titles");
    Is("the firmware, files and folders", Get(own / "firmware/a.nca") == "one" && Get(own / "firmware/b.nca/00") == "two");
    Is("nothing else comes along", !fs::exists(own / "keys/notes.txt") && !fs::exists(own / "firmware/readme.txt"));
    Is("nothing is left lying about", !fs::exists(own / "keys.copying") && !fs::exists(own / "firmware.copying") && !fs::exists(request));
    Is("the other folder is as it was", Get(old / "keys/prod.keys") == "their keys" && Get(old / "firmware/b.nca/00") == "two");
    Is("once only", !Run(request, own, &result, &folder));
    Put(own / "keys/prod.keys", "new keys"), fs::remove_all(own / "firmware");
    Is("only what is missing", Copy(old, own).error.empty() && Get(own / "keys/prod.keys") == "new keys" && HasFirmware(own));
    Is("both here: nothing to copy", !Copy(old, own).error.empty());
    fs::remove_all(own / "firmware"), fs::remove_all(own / "keys");
    Put(own / "firmware", "a file is in the way");
    const Result half = Copy(old, own);
    Is("one that fails is said, the other still comes", !half.error.empty() && half.copied.keys && !half.copied.firmware && HasKeys(own) && !fs::exists(own / "firmware.copying"));
    fs::remove_all(work);
    std::printf("%s\n", failed ? "FAILED" : "PASS");
    return failed != 0;
}
