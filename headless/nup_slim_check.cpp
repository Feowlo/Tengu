// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for nup_slim.h, with made-up files: a base game with an update, with an older update too, with nothing
// doubled, damaged ones, ended at every step (by a stop and by a kill), and a storage without room.
#include "loader_standin.h"
#include "nup_make.h"

#include <sys/wait.h>

#include <cassert>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;
using namespace Eden::NupSlim;
#undef assert
#define assert(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

using namespace Eden::NupMake;
// The game as it is seen, with its data.
static std::map<std::string, Bytes> Seen(const std::string& path) {
    const Bytes all = ReadFile(path);
    const Handle in(::open(path.c_str(), O_RDONLY));
    Toc toc;
    assert(toc.Load(in.get(), all.size()));
    std::map<std::string, Bytes> out;
    for (const auto& [name, index] : View(toc)) {
        const File& file = toc.files[index];
        const auto from = all.begin() + static_cast<std::ptrdiff_t>(file.extent_offset);
        out[name] = Bytes(from, from + static_cast<std::ptrdiff_t>(file.extent_size));
        std::array<std::uint8_t, 32> digest;
        Toc::Digest(out[name], digest.data());
        assert(digest == file.sha256);
    }
    for (const Package& p : toc.packages) {
        const auto from = all.begin() + static_cast<std::ptrdiff_t>(p.meta_offset);
        out["meta" + std::to_string(p.kind) + std::to_string(p.version)] = Bytes(from, from + p.meta_size);
    }
    return out;
}
static bool Alone(const std::string& folder) { // nothing but the .nup files themselves
    for (const auto& entry : fs::directory_iterator(folder))
        if (entry.path().extension() != ".nup") return false;
    return true;
}

int main(int count, char** arguments) {
    assert(count == 2 || count == 3); // (the page helper's program: tools/check-disk-writer.sh)
    const std::string folder = arguments[1], path = folder + "/a game.nup";
    const Bytes same = Random(70'000), music = Random(900'000);
    const Part base{0, 0, {{"main", Random(9000)}}, {{"data.arc", Random(5'000'001)}, {"same", same}, {"only", Random(333)}, {"empty", {}}, {"music", music}}};
    const Part older{1, 1, {}, {{"data.arc", Random(4'000'000)}, {"old only", Random(5000)}}};
    const Part newest{1, 2, {{"main", Random(9100)}}, {{"data.arc", Random(5'100'003)}, {"same", same}, {"new", Random(77)}}};
    const Part extra{2, 0, {}, {{"dlc", Random(40'000)}, {"music again", music}, {"data.arc", Random(1000)}}, 0x1077};

    const auto slim = [&](const std::vector<Part>& parts, std::uint64_t at_least) {
        Make(path, parts);
        const auto before = Seen(path);
        const std::uint64_t size = fs::file_size(path);
        const Found found = Look(path);
        assert(found.error == Error::none && found.size == size && found.saving >= at_least && !found.worth); // (too small to offer)
        std::uint64_t last = 0;
        Watcher watch;
        watch.progress = [&](std::uint64_t done, std::uint64_t total) { assert(done >= last && done <= total); last = done; };
        assert(Slim(path, watch) == Error::none);
        assert(fs::file_size(path) == size - found.saving && Seen(path) == before && Alone(folder));
        assert(Slim(path) == Error::nothing); // once is enough
        assert(Seen(path) == before);
    };
    slim({base, newest}, 5'000'001 + 70'000);
    slim({newest, extra, base}, 5'000'001 + 70'000 + 900'000);
    std::puts("base + update, add-on: smaller, the same game");
    // Several updates, or a file made from separate ones: each can be the one that is played. Never offered, never done.
    const auto refused = [&] {
        const Bytes all = ReadFile(path);
        const Found found = Look(path);
        assert(found.error == Error::nothing && !found.worth && found.saving == 0 && found.size == all.size());
        assert(Slim(path) == Error::nothing && ReadFile(path) == all && Alone(folder));
    };
    Make(path, {base, older, newest});
    refused();
    Make(path, {base, newest}, true);
    refused();
    std::puts("several updates, or one of a joined file: left as it is");

    // Written by the page helper, and with that lost on the way: the same file.
    if (count == 3) {
        LoaderStandIn loader(arguments[2], fs::file_size(arguments[2]));
        Make(path, {newest, extra, base});
        const Bytes before = ReadFile(path);
        assert(Slim(path) == Error::none);
        const Bytes smaller = ReadFile(path);
        for (const long limit : {LoaderStandIn::kNever, 60l, 200l, 1'000'000l, 5'000'000l, 6'000'000l}) {
            loader.to_helper = limit;
            WriteFile(path, before);
            Eden::Disk::Writers helper({arguments[2], loader.port, folder, folder, {}});
            assert(Slim(path, {}, &helper) == Error::none && ReadFile(path) == smaller && Alone(folder));
            assert(helper.on() == (limit == LoaderStandIn::kNever) && (helper.by_app.bytes() == 0) == helper.on());
        }
        std::puts("written by the page helper, and with it lost on the way: the same file");
    }

    // Nothing doubled: refused, untouched. An update of another title does not count.
    Make(path, {base});
    Bytes whole = ReadFile(path);
    assert(Look(path).saving == 0 && Slim(path) == Error::nothing && ReadFile(path) == whole);
    Part other = newest;
    other.title = 0x99;
    other.romfs.erase("same");
    Make(path, {base, other});
    whole = ReadFile(path);
    assert(Slim(path) == Error::nothing && ReadFile(path) == whole);
    std::puts("nothing doubled: left alone");

    // The base file is also the newest update's own under another name: its data has to stay.
    {
        Make(path, {base, newest});
        Bytes all = ReadFile(path);
        Superblock super;
        std::memcpy(&super, all.data(), sizeof(super));
        Toc toc;
        {
            const Handle in(::open(path.c_str(), O_RDONLY));
            assert(toc.Load(in.get(), all.size()));
        }
        const auto tree = Tree(toc, toc.packages[0].romfs_dir);
        const Dir& update = toc.dirs[toc.packages[1].romfs_dir];
        for (std::uint32_t i = 0; i < update.child_count; ++i) {
            const File& file = toc.files[toc.children[update.first_child + i] - toc.dirs.size()];
            if (toc.Name(file.name_offset, file.name_length) != "new") continue;
            const std::uint32_t shared = static_cast<std::uint32_t>(toc.dirs.size()) + tree.at("data.arc");
            // (its name too is the base file's then: the update has two of one name, the last one counts)
            std::memcpy(toc.bytes.data() + toc.FileAt(toc.files.size()) + 4 * (update.first_child + i), &shared, 4);
        }
        Toc::Digest(toc.bytes, super.toc_sha256);
        std::memcpy(all.data(), &super, sizeof(super));
        std::copy(toc.bytes.begin(), toc.bytes.end(), all.begin() + static_cast<std::ptrdiff_t>(super.toc_offset));
        WriteFile(path, all);
        const auto before = Seen(path);
        const Error error = Slim(path);
        assert(error == Error::none || error == Error::nothing);
        assert(Seen(path) == before);
    }
    std::puts("a record shared by base and update: the same game");

    // Damaged: every byte of the table and the superblock, turned.
    Part little = base, little_update = newest;
    little.romfs["data.arc"] = Random(20'000);
    little.romfs["music"] = Random(3000);
    little_update.romfs["data.arc"] = Random(21'000);
    Make(path, {little, little_update});
    whole = ReadFile(path);
    Superblock super;
    std::memcpy(&super, whole.data(), sizeof(super));
    for (std::size_t at = 0; at < super.toc_offset + super.toc_size; at += at < 128 ? 1 : 13) {
        if ((at >= 4 && at < 8) || (at >= 80 && at < 128)) continue; // (the header's size and version, the file's ID)
        Bytes bad = whole;
        bad[at] ^= 0x41;
        WriteFile(path, bad);
        assert(Look(path).error == Error::damaged && Slim(path) == Error::damaged && ReadFile(path) == bad);
    }
    // A table that is whole and says nonsense: no crash, no loop, no file touched.
    for (int round = 0; round < 3000; ++round) {
        Bytes bad = whole;
        const std::size_t at = super.toc_offset + dice() % super.toc_size;
        bad[at] = static_cast<std::uint8_t>(dice());
        if (round % 2) bad[super.toc_offset + dice() % super.toc_size] ^= static_cast<std::uint8_t>(1 << dice() % 8);
        Superblock lies = super;
        Toc::Digest(Bytes(bad.begin() + 128, bad.begin() + 128 + static_cast<std::ptrdiff_t>(super.toc_size)), lies.toc_sha256);
        std::memcpy(bad.data(), &lies, sizeof(lies));
        WriteFile(path, bad);
        (void)Look(path);
        if (round % 100 == 0 && Slim(path) != Error::none) assert(ReadFile(path) == bad);
    }
    WriteFile(path, Bytes(whole.begin(), whole.end() - 100)); // cut short
    assert(Slim(path) == Error::damaged && Alone(folder));
    std::puts("damaged tables: refused, untouched");

    // Stopped at any point: the original, and nothing beside it.
    WriteFile(path, whole);
    int stops = 0;
    for (int after = 0;; ++after) {
        int asked = 0;
        Watcher watch;
        watch.stop = [&] { return asked++ >= after; };
        const Error error = Slim(path, watch);
        assert(Alone(folder));
        if (error == Error::none) break;
        assert(error == Error::cancelled && ReadFile(path) == whole);
        ++stops;
    }
    assert(stops > 8);
    // Killed at any step: the old file or the new one, whole; what is left is named as ours.
    const auto seen = Seen(path);
    for (const char* step : {"begun", "copied", "written", "compared", "replaced"}) {
        WriteFile(path, whole);
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            Watcher watch;
            watch.step = [&](const char* name) { if (std::strcmp(name, step) == 0) ::_exit(9); };
            (void)Slim(path, watch);
            ::_exit(1);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 9);
        const bool replaced = std::strcmp(step, "replaced") == 0;
        assert(replaced ? Seen(path) == seen : ReadFile(path) == whole);
        assert(fs::exists(path + std::string(kPart)) != replaced);
        if (!replaced) assert(Slim(path) == Error::none && Seen(path) == seen); // again, over what was left
        assert(Alone(folder));
    }
    std::puts("stopped and killed at every step: one whole file");

    // The original changed while it was read: the changed one stays.
    WriteFile(path, whole);
    Watcher watch;
    watch.step = [&](const char* name) {
        if (std::strcmp(name, "written") == 0) {
            Bytes longer = whole;
            longer.push_back(1);
            WriteFile(path + "2", longer);
            fs::rename(path + "2", path);
        }
    };
    assert(Slim(path, watch) == Error::changed && fs::file_size(path) == whole.size() + 1 && Alone(folder));
    // The new file came out wrong (a bad drive): thrown away.
    WriteFile(path, whole);
    watch.step = [&](const char* name) {
        if (std::strcmp(name, "written") != 0) return;
        std::fstream part(path + std::string(kPart), std::ios::in | std::ios::out | std::ios::binary);
        part.seekp(-60'000, std::ios::end);
        part.put('x').put('y').put('z');
    };
    assert(Slim(path, watch) == Error::different && ReadFile(path) == whole && Alone(folder));
    // No room (a small storage, when the check may make one).
    if (const char* small = std::getenv("SMALL_STORAGE")) {
        const std::string there = std::string(small) + "/a.nup";
        WriteFile(there, whole);
        assert(Slim(there) == Error::no_space && ReadFile(there) == whole && Alone(small));
        std::puts("too little space: refused");
    } else {
        assert(!Eden::Disk::RoomFor(folder, 1ull << 62));
    }
    std::puts("nup_slim PASS");
    return 0;
}
