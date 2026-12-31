#!/usr/bin/env python3
"""Host check of the cheat files (headless/cheats_files.h, headless/cheats.h): which are for a
version of the game, how many may be on, and which run. The sample is made up.
NLOHMANN_INCLUDE names a folder holding nlohmann/json.hpp when the compiler has none of its own."""
from pathlib import Path
import os, subprocess, tempfile
root = Path(__file__).resolve().parents[1]
code = r"""
#include "cheats_files.h"
#include <array>
#include <cassert>
#include <cstdlib>
using namespace Eden;
namespace fs = std::filesystem;

struct Entry {
    unsigned cheat_id;
    bool enabled;
    struct { std::array<char, 64> readable_name; unsigned num_opcodes; } definition;
};
static Entry Make(unsigned id, const char* name) {
    Entry entry{id, true, {}};
    std::snprintf(entry.definition.readable_name.data(), 64, "%s", name);
    entry.definition.num_opcodes = 3;
    return entry;
}

int main(int, char** argv) {
    // A player's own file, by the version of the game.
    const std::string mods = std::string(argv[1]) + "/mods";
    const std::uint64_t title = 0x0100ABCD0000F000ull;
    const std::string mod = mods + "/0100ABCD0000F000/Cheats";
    const auto write = [](const std::string& path, const std::string& text) {
        fs::create_directories(fs::path(path).parent_path());
        std::ofstream(path, std::ios::binary) << text;
    };
    const std::string build_id = std::string("ffeeddccbbaa9988") + std::string(48, '0');
    assert(CheatFiles::FileId(build_id) == "FFEEDDCCBBAA9988");
    write(mod + "/cheats/" + CheatFiles::FileId(build_id) + ".txt", "[Only one]\n04000000 00000000 00000001\n");
    const auto listed = Mods::List(mods, title);
    assert(listed.size() == 1 && listed[0].name == "Cheats" && listed[0].kinds == Mods::kCheats && !CheatFiles::Ours(mod));
    assert(CheatFiles::NamesFor(mod, {build_id}) == std::set<std::string>{"#Only one"});
    assert(CheatFiles::NamesFor(mod, {std::string(64, 'A')}).empty());

    // More than 1024 code words on: none would run, so the launcher says so.
    const std::uint64_t many = 0x0100ABCD00020000ull;
    std::string big;
    std::vector<std::string> picked;
    for (int i = 0; i < 6; ++i) {
        big += "[c" + std::to_string(i) + "]\n";
        for (int line = 0; line < 66; ++line) big += "04000000 00000000 00000001\n"; // 198 words
        picked.push_back("Trainer#c" + std::to_string(i));
    }
    write(mods + "/0100ABCD00020000/Trainer/cheats/00112233445566AA.txt", big);
    const auto trainer = Mods::List(mods, many);
    const std::vector<std::string> build{std::string("00112233445566AA") + std::string(48, '0')};
    assert(!CheatFiles::TooManyOn(trainer, {}, {}, build));
    assert(!CheatFiles::TooManyOn(trainer, {}, {picked.begin(), picked.begin() + 5}, build));
    assert(CheatFiles::TooManyOn(trainer, {}, picked, build) && CheatFiles::TooManyOn(trainer, {}, picked, {}));
    assert(!CheatFiles::TooManyOn(trainer, {"Trainer"}, picked, build));
    assert(!CheatFiles::TooManyOn(trainer, {}, picked, {std::string(64, 'B')}));

    // Every downloaded cheat starts off, its master code with it; other mods run as before.
    const std::vector<Entry> list{Make(0, "Master"), Make(1, "Endless lamps"), Make(2, "Big (hop)")};
    std::vector<Entry> out;
    Cheats::Append(out, list, Cheats::kDatabaseMod);
    assert(!out[0].enabled && !out[1].enabled && !out[2].enabled && !Cheats::AnyOn());
    Cheats::DatabaseOn() = {Cheats::Key(Cheats::kDatabaseMod, "Big (hop)")};
    out.clear();
    Cheats::Append(out, list, Cheats::kDatabaseMod);
    assert(out[0].enabled && !out[1].enabled && out[2].enabled && Cheats::AnyOn());
    Cheats::AnyOnStore() = false;
    Cheats::Off() = {Cheats::Key("mine", "Endless lamps"), Cheats::Key("mine", "Big (hop)")};
    out.clear();
    Cheats::Append(out, std::vector<Entry>{list[1], list[2]}, "mine");
    assert(!out[0].enabled && !out[1].enabled && !Cheats::AnyOn());
    Cheats::Append(out, list, "mine");
    assert(Cheats::AnyOn()); // the player's master code runs with its mod
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / 'cheats.cpp'
    source.write_text(code, encoding='utf-8')
    exe = Path(tmp) / 'cheats'
    include = os.environ.get('NLOHMANN_INCLUDE')
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(root / 'headless'), *(['-isystem', include] if include else []),
                    str(source), '-o', str(exe)], check=True)
    subprocess.run([str(exe), tmp], check=True)
print('cheat files: version filter, too many on, off by default PASS')
