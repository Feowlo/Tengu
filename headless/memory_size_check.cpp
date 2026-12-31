// Host check of the console memory size (memory_size.h): the game's choice, what Auto learns and
// starts with, the mods' hint and size, and the launcher's notice.
// Build: c++ -std=c++20 -UNDEBUG -I<nlohmann include> memory_size_check.cpp && ./a.out
#include "memory_size.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace Eden;

static void Write(const fs::path& path, std::size_t bytes, const std::string& text = {}) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    if (!text.empty()) out << text;
    if (bytes) {
        out.seekp(static_cast<std::streamoff>(bytes - 1));
        out.put('\0');
    }
}

int main() {
    char directory[] = "/tmp/eden-memory-size-XXXXXX";
    assert(mkdtemp(directory));
    const std::string file = std::string(directory) + "/eglantineps5.json";
    constexpr uint64_t title = 0x0100000000010000ull;

    // The game's choice: Auto until one is saved, and back.
    assert(MemorySize::LoadChoice(title, file) == -1);
    assert(MemorySize::SaveChoice(title, 1, file) && MemorySize::LoadChoice(title, file) == 1);
    assert(MemorySize::SaveChoice(title, -1, file) && MemorySize::LoadChoice(title, file) == -1);
    assert(!MemorySize::SaveChoice(title, 3, file) && !MemorySize::SaveChoice(0, 0, file));

    // The set of mods: the same whatever their order, another with another version or mod.
    const std::string set = MemorySize::SetKey({"b", "a"}, "");
    assert(set == MemorySize::SetKey({"a", "b"}, "") && set.size() == 16);
    assert(set != MemorySize::SetKey({"a", "b"}, "v1") && set != MemorySize::SetKey({"a"}, ""));

    // Nothing learned: Auto starts at 4 GB, a hand-chosen size as chosen.
    std::string line;
    assert(MemorySize::Choose(title, -1, set, 4, {}, false, line, file) == 4 && MemorySize::Current().automatic);
    assert(MemorySize::Choose(title, 2, set, 4, {}, false, line, file) == 8 && !MemorySize::Current().automatic);
    // A size chosen by hand does not grow.
    assert(!MemorySize::Grow("test"));

    // Auto runs out: 6 GB is kept for the set, once a session, then 8 GB, and no more.
    (void)MemorySize::Choose(title, -1, set, 4, {}, false, line, file);
    assert(MemorySize::Grow("test") && !MemorySize::Grow("test again"));
    {
        const auto learned = MemorySize::LoadLearned(title, set, file);
        assert(learned.needed == 6 && learned.last == 6 && !learned.for_mods);
        assert(MemorySize::Choose(title, -1, set, 4, {}, false, line, file) == 6);
        assert(MemorySize::Grow("test") && MemorySize::LoadLearned(title, set, file).needed == 8);
        assert(MemorySize::Choose(title, -1, set, 4, {}, false, line, file) == 8 && !MemorySize::Grow("test"));
        // Another set of mods starts again from 4 GB.
        assert(MemorySize::Choose(title, -1, MemorySize::SetKey({"c"}, ""), 4, {}, false, line, file) == 4);
        // The notice names the last size.
        assert(MemorySize::TakeNotice(file) == "This game needed more memory. It now starts with 8 GB.");
    }
    {
        assert(MemorySize::LoadLearned(title, MemorySize::SetKey({"c"}, ""), file).needed == 0);
        // At most kKeptSets sets are kept.
        for (int i = 0; i < 20; ++i)
            assert(MemorySize::SaveLearned(title, MemorySize::SetKey({std::to_string(i)}, ""), 8, 8, false, file));
        const auto document = Settings::Load(file);
        assert(document["games"][Settings::TitleKey(title)]["memory_auto"]["needs"].size() == MemorySize::kKeptSets);
        // A start at 4 GB forgets the last size (the launcher's "Auto" alone), not the sets.
        assert(MemorySize::SaveLearned(title, {}, 0, 4, false, file));
        assert(MemorySize::LoadLearned(title, MemorySize::SetKey({"19"}, ""), file).needed == 8);
        assert(MemorySize::LoadLearned(title, {}, file).last == 0);
    }

    // The notice: once, in the words the launcher translates.
    {
        auto document = Settings::Load(file);
        document["memory_notice"] = 6;
        assert(Settings::Write(document, file));
        const std::string words = MemorySize::TakeNotice(file);
        assert(words == "This game needed more memory. It now starts with 6 GB.");
        assert(MemorySize::NoticeSize(words) == 6 && MemorySize::NoticeSize("Something else.") == 0);
        assert(MemorySize::TakeNotice(file).empty());
    }

    // The mods: a hint file, then the size of their game files.
    {
        const fs::path root = fs::path(directory) / "mods";
        const fs::path game = root / Mods::TitleName(title);
        Write(game / "Small" / "romfs" / "a.bin", 1 << 20);
        Write(game / "Hinted" / "exefs" / "x.pchtxt", 0, "@nsobid-0\n");
        Write(game / "Hinted" / MemorySize::kHintFile, 0, " 8 GB\n");
        std::string why;
        assert(MemorySize::ModsSize(root.string(), title, {"Small"}, why) == 4);
        assert(MemorySize::ModsSize(root.string(), title, {"Small", "Hinted"}, why) == 8 && why.find("Hinted") != std::string::npos);
        // Sparse files: large in size, nothing on the disk.
        Write(game / "Large" / "romfs" / "textures" / "a.bin", (2ull << 30));
        Write(game / "Large" / "romfs" / "textures" / "b.bin", (1ull << 30) + 4096);
        assert(MemorySize::ModsSize(root.string(), title, {"Small"}, why) == 4);
        assert(MemorySize::ModsSize(root.string(), title, {"Small", "Large"}, why) == 6);
        // A mod switched off does not count.
        assert(MemorySize::ModsSize(root.string(), title, {}, why) == 4);
        // Auto takes the larger of the mods' size and what was learned.
        assert(MemorySize::Choose(title, -1, "fresh-set", 6, "mods", false, line, file) == 6);
        assert(MemorySize::LoadLearned(title, {}, file).for_mods && MemorySize::LoadLearned(title, {}, file).last == 6);
        // With the guest's memory taken whole Auto stays at 4 GB.
        assert(MemorySize::Choose(title, -1, "fresh-set", 6, "mods", true, line, file) == 4);
        assert(line.find("at most") != std::string::npos && !MemorySize::Grow("test"));
    }
    fs::remove_all(directory);
    std::puts("Console memory size: choice, Auto's learned sizes, mods, notice PASS");
}
