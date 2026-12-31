// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for mods_pack.h and packed_file.h, with made-up mods: read back at random from several threads, damaged
// files, equal files shared by several mods and one of them removed by hand, shared files missing, damaged and no longer
// named, folders that cannot be read, what earlier builds left, unpacking, stops and kills at every step, and files
// changed by hand meanwhile. With a second argument it measures the levels instead.
#include "mods_pack.h"

#include <sys/wait.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

namespace fs = std::filesystem;
using namespace Eden;
#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

using Bytes = std::vector<unsigned char>;
static std::mt19937_64 dice(11);
static Bytes Noise(std::size_t size) {
    Bytes out(size);
    for (auto& byte : out) byte = static_cast<unsigned char>(dice());
    return out;
}
// Like a model packed with a simple packer: gets smaller, but not much.
static Bytes Half(std::size_t size) {
    Bytes out(size);
    for (std::size_t i = 0; i < size; ++i)
        out[i] = i % 3 == 0 ? static_cast<unsigned char>(i / 900) : static_cast<unsigned char>(dice() % 97);
    return out;
}
static Bytes Load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void Save(const fs::path& path, const Bytes& data) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

static std::string Root(const std::string& mod) { return mod.substr(0, mod.find("/mods/") + 5); }
static std::vector<ModsPack::Entry> List_(const std::vector<std::string>& mods) { return ModsPack::List(Root(mods.front()), mods); }
using Tree = std::map<std::string, Bytes>; // the game files as the game sees them
static Tree Seen(const std::string& mod) {
    Tree out;
    for (const ModsPack::Entry& entry : List_({mod})) {
        if (entry.stale) continue;
        const ModsPack::Content from(entry);
        CHECK(from && from.size() == entry.size);
        Bytes data(entry.size);
        CHECK(data.empty() || from.Read(data.data(), data.size(), 0));
        const std::string name = entry.folder.substr(mod.size()) + "/" + entry.real;
        CHECK(out.emplace(name, std::move(data)).second); // never twice
    }
    return out;
}
static fs::path Store(const std::string& root) { return Packed::SharedFolder(root); }
static std::vector<fs::path> Stored(const std::string& root) {
    std::vector<fs::path> out;
    if (fs::exists(Store(root)))
        for (const auto& entry : fs::directory_iterator(Store(root))) out.push_back(entry.path());
    std::sort(out.begin(), out.end());
    return out;
}
static std::uint64_t Taken(const std::string& root) { // the mods and what they share
    std::uint64_t bytes = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        if (entry.is_regular_file() && entry.path().filename() != Packed::kMark) bytes += entry.file_size();
    for (const fs::path& path : Stored(root)) bytes += fs::file_size(path);
    return bytes;
}
static std::vector<ModsPack::Entry> Packed_(const std::string& mod) {
    auto out = List_({mod});
    std::erase_if(out, [](const auto& entry) { return !entry.packed; });
    return out;
}

static void Files(const std::string& folder) {
    for (const std::size_t size : {std::size_t{1}, Packed::kFrame - 1, Packed::kFrame, Packed::kFrame + 1, std::size_t{5'000'003}}) {
        const Bytes plain = Half(size);
        Bytes made;
        const Packed::Write write = [&](const void* data, std::size_t count) {
            made.insert(made.end(), static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + count);
            return true;
        };
        Packed::Writer writer(3);
        for (std::size_t at = 0; at < size; at += Packed::kFrame)
            CHECK(writer.Frame(plain.data() + at, std::min(Packed::kFrame, size - at), write) != 0);
        CHECK(writer.Finish(write));
        const auto reader_of = [](const Bytes& from, std::uint64_t real) {
            return Packed::Reader([&from](void* data, std::size_t count, std::uint64_t at) {
                if (at + count > from.size()) return false;
                std::memcpy(data, from.data() + at, count);
                return true;
            }, from.size(), real);
        };
        // Any part, from several threads at once.
        Packed::Reader reader = reader_of(made, size);
        std::vector<std::thread> threads;
        std::atomic<int> wrong{0};
        for (int t = 0; t < 6; ++t)
            threads.emplace_back([&, t] {
                std::mt19937_64 own(static_cast<unsigned>(t));
                Bytes part(700'000);
                for (int i = 0; i < 400; ++i) {
                    const std::size_t at = own() % (size + 10), count = own() % (i % 4 ? 5000 : part.size());
                    const std::size_t there = at >= size ? 0 : std::min(count, size - at);
                    if (reader.Read(part.data(), count, at) != there || (there && std::memcmp(part.data(), plain.data() + at, there) != 0)) ++wrong;
                }
            });
        for (auto& thread : threads) thread.join();
        CHECK(wrong == 0);
        // Damaged anywhere: an error or the right bytes, never others.
        Bytes out(size);
        for (int i = 0; i < 300; ++i) {
            Bytes bad = made;
            const std::size_t at = i < 60 ? bad.size() - 1 - static_cast<std::size_t>(i) % std::min<std::size_t>(bad.size(), 60) : dice() % bad.size();
            bad[at] ^= static_cast<unsigned char>(1 + dice() % 255);
            Packed::Reader damaged = reader_of(bad, size);
            const std::size_t got = damaged.Read(out.data(), size, 0);
            CHECK(got <= size && std::memcmp(out.data(), plain.data(), got) == 0);
            if (at < bad.size() - 60) CHECK(got < size);
        }
        const Bytes cut(made.begin(), made.end() - 5);
        CHECK(reader_of(cut, size).Read(out.data(), size, 0) == 0);
        CHECK(reader_of(made, size + 1).Read(out.data(), 1, 0) == 0); // not what its name says
        // What zstd's own program makes of it.
        if (std::system("command -v zstd > /dev/null") == 0) {
            Save(folder + "/pc.zst", made);
            CHECK(std::system(("zstd -q -f -d '" + folder + "/pc.zst' -o '" + folder + "/pc'").c_str()) == 0 && Load(folder + "/pc") == plain);
        }
    }
    const std::string sum(64, 'e');
    const auto one = Packed::Parse(Packed::Make("a.b.szs", 0x1234, sum));
    CHECK(one && one->real == "a.b.szs" && one->size == 0x1234 && one->sum == sum);
    CHECK(!Packed::Parse("a.12." + std::string(64, 'E') + ".tzr") && !Packed::Parse("a.12.tzr") && !Packed::Parse(sum + ".tzr") && !Packed::Parse("a." + sum + ".tzr"));
    const auto name = Packed::Parse(Packed::Make("a.b.szs", 0x1234));
    CHECK(name && name->real == "a.b.szs" && name->size == 0x1234);
    for (const char* no : {"a.szs", "a.tzs", ".12.tzs", "a.12G.tzs", "a..tzs", "a.0.tzs", "12.tzs", "a.1234567890123456.tzs"})
        CHECK(!Packed::Parse(no));
    std::puts("compressed files: random reads from 6 threads, damage, names");
}

struct Mods_ {
    std::string root, one, two, other;
    Tree was_one, was_two, was_other;
};
static Mods_ Setup(const std::string& folder) {
    fs::remove_all(folder);
    Mods_ m{folder + "/mods", folder + "/mods/0100ABCD0000F000/One", folder + "/mods/0100ABCD0000F000/Two",
            folder + "/mods/Pack/contents/0100ABCD00010000", {}, {}, {}};
    dice.seed(5);
    const Bytes shared = Half(900'000), song = Noise(700'000);
    Save(m.one + "/romfs/Course/a.szs", Half(1'500'000));
    Save(m.one + "/romfs/Course/shared.szs", shared);
    Save(m.one + "/romfs/song.bfstm", song);
    Save(m.one + "/romfs/alone.bfstm", Noise(300'000));
    Save(m.one + "/romfs/small.bin", Half(60'000));
    Save(m.one + "/romfs/empty.bin", {});
    Save(m.one + "/romfs/skyline/plugins/x.nro", Half(200'000));
    Save(m.one + "/exefs/main", Half(200'000));
    Save(m.two + "/romfs/Course/shared.szs", shared);
    Save(m.two + "/romfs/Course/b.szs", Half(1'500'000)); // as large as One's, another content
    Save(m.two + "/romfs/again/song.bfstm", song);
    Save(m.other + "/romfs/music/song.bfstm", song);
    m.was_one = Seen(m.one);
    m.was_two = Seen(m.two);
    m.was_other = Seen(m.other);
    CHECK(m.was_one.size() == 6 && m.was_two.size() == 3 && m.was_other.size() == 1); // (the plugin is left out)
    return m;
}
static unsigned batch = ModsPack::kBatch;
static std::function<std::uint64_t()> free_room;
static ModsPack::Error Run(const Mods_& m, std::vector<std::string> chosen, bool pack, ModsPack::Watcher watch = {},
                           ModsPack::Job::Totals* totals = nullptr) {
    ModsPack::Job job(m.root, std::move(chosen), {m.one, m.other, m.two}, {3, 3, nullptr, batch, free_room}, std::move(watch));
    const ModsPack::Error error = pack ? job.Pack() : job.Unpack();
    if (totals) *totals = job.totals();
    CHECK(!fs::exists(ModTemp::Root(m.root)) || fs::is_empty(ModTemp::Root(m.root)));
    return error;
}
static bool AllThere(const Mods_& m) {
    return Seen(m.one) == m.was_one && (!fs::exists(m.two) || Seen(m.two) == m.was_two) && Seen(m.other) == m.was_other;
}

static void Packing(const std::string& folder) {
    Mods_ m = Setup(folder);
    const std::vector<std::string> every{m.one, m.other, m.two};
    const std::uint64_t before = Taken(m.root);
    const ModsPack::Measured guess = ModsPack::Measure(m.root, {m.one, m.two}, every);
    std::uint64_t done = 0;
    ModsPack::Watcher watch;
    std::mutex lock;
    watch.progress = [&](std::uint64_t now, std::uint64_t total) {
        const std::lock_guard held(lock);
        CHECK(now <= total && total > 0);
        done = std::max(done, now);
    };
    ModsPack::Job::Totals totals;
    CHECK(Run(m, {m.one, m.two}, true, watch, &totals) == ModsPack::Error::none && totals.failed == 0 && totals.shared == 5);
    CHECK(AllThere(m) && done > 0 && Stored(m.root).size() == 2);
    const std::uint64_t after = Taken(m.root), saved = before - after;
    CHECK(saved > 700'000 * 2 + 900'000 && totals.before - totals.after == saved);
    std::printf("saved %llu, guessed %llu\n", (unsigned long long)saved, (unsigned long long)guess.all.possible);
    CHECK(guess.all.possible > saved / 10 * 8 && guess.all.possible < saved / 10 * 12);
    CHECK(guess.mods.size() == 2 && guess.mods[0].possible > 0 && guess.all.packed == 0);
    CHECK(fs::exists(m.one + "/romfs/alone.bfstm") && fs::exists(m.one + "/romfs/small.bin")); // no smaller, too small
    CHECK(fs::exists(m.one + "/romfs/skyline/plugins/x.nro") && fs::exists(m.one + "/exefs/main"));
    CHECK(Packed::Marked(m.one) && Packed::Marked(m.two) && Packed::Marked(m.other));
    // What each mod takes: its part of the shared ones. All together is what there is.
    const auto measured = ModsPack::Measure(m.root, every, every);
    CHECK(measured.all.packed == 7 && measured.all.stored < measured.all.size && measured.all.possible == 0);
    std::uint64_t game_files = 0;
    for (const auto& mod : measured.mods) game_files += mod.stored;
    CHECK(game_files == measured.all.stored && after - 400'000 - measured.all.stored < 10);
    // Each of a shared file's names tells all of it, and a PC's zstd reads what it means.
    const auto song = Packed_(m.other).at(0);
    CHECK(song.sum.size() == 64 && song.shared == (Store(m.root) / Packed::Make(song.sum, song.size)).string() && song.stored < 200);
    // Again: nothing to do.
    CHECK(Run(m, {m.one, m.two}, true) != ModsPack::Error::write && AllThere(m) && Taken(m.root) == after);

    // One of the three taken away by hand: the others are whole, and stay so after the next job. What only it had goes.
    const Mods_ kept = m;
    fs::remove_all(m.two);
    CHECK(AllThere(m) && Stored(m.root).size() == 2);
    CHECK(Run(m, {m.one}, true) != ModsPack::Error::write && AllThere(m) && Stored(m.root).size() == 2); // (One has both still)
    // Unpacked: the very files there were, and no trace; the third still has its song.
    CHECK(Run(m, {m.one}, false) == ModsPack::Error::none && AllThere(m));
    CHECK(Packed_(m.one).empty() && !Packed::Marked(m.one) && Packed_(m.other).size() == 1 && Stored(m.root).size() == 1);
    CHECK(Load(m.one + "/romfs/song.bfstm") == m.was_one.at("/romfs/song.bfstm"));
    CHECK(Run(m, {m.one}, false) == ModsPack::Error::nothing);
    CHECK(Run(m, {m.other}, false) == ModsPack::Error::none && AllThere(m) && !fs::exists(Store(m.root)));
    std::puts("three mods with equal files, one removed by hand, the others unpacked");

    // One mod alone, then the other: the second finds the first one's.
    m = Setup(folder);
    CHECK(Run(m, {m.one}, true) == ModsPack::Error::none && Run(m, {m.two}, true) == ModsPack::Error::none && AllThere(m));
    CHECK(Taken(m.root) == after);

    // Written over by hand: only that mod changes, and the new file counts.
    const Bytes newer = Half(500'000);
    Save(m.two + "/romfs/Course/shared.szs", newer);
    m.was_two["/romfs/Course/shared.szs"] = newer;
    CHECK(AllThere(m));
    CHECK(Run(m, {m.two}, true) == ModsPack::Error::none && AllThere(m) && !fs::exists(m.two + "/romfs/Course/shared.szs"));
    // Damaged on the disk: unpacking says so and leaves it; the rest is unpacked.
    const auto packed = Packed_(m.one);
    const auto bad = std::find_if(packed.begin(), packed.end(), [](const auto& entry) { return entry.real == "a.szs"; });
    CHECK(bad != packed.end());
    const auto damage = [](const std::string& path) {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(1000);
        file.put('?').put('!');
    };
    damage(bad->Path());
    CHECK(Run(m, {m.one}, false) == ModsPack::Error::write && fs::exists(bad->Path()) && Packed_(m.one).size() == 1 && Packed::Marked(m.one));
    std::puts("one mod after the other, changed by hand, damaged");
}

static void Shared(const std::string& folder) {
    // As an earlier build left them, every mod with its own compressed one: they move into the shared folder as they are.
    Mods_ m = Setup(folder);
    std::vector<std::string> olds;
    for (const auto& entry : List_({m.one, m.two, m.other})) {
        if (entry.size <= ModsPack::kSmall || entry.real == "alone.bfstm") continue;
        const Bytes plain = Load(entry.Path());
        Bytes made;
        const Packed::Write write = [&](const void* data, std::size_t count) {
            made.insert(made.end(), static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + count);
            return true;
        };
        Packed::Writer writer(entry.mod == 0 ? 9 : 5);
        for (std::size_t at = 0; at < plain.size(); at += Packed::kFrame) CHECK(writer.Frame(plain.data() + at, std::min(Packed::kFrame, plain.size() - at), write) != 0);
        CHECK(writer.Finish(write));
        Save(entry.folder + "/" + Packed::Make(entry.real, entry.size), made);
        fs::remove(entry.Path());
        olds.push_back(entry.real);
    }
    for (const auto& mod : {m.one, m.two, m.other}) Save(mod + "/" + Packed::kMark, {'x'});
    CHECK(AllThere(m) && olds.size() == 7);
    const ModsPack::Measured guess = ModsPack::Measure(m.root, {m.one, m.two, m.other}, {m.one, m.other, m.two});
    const std::uint64_t before = Taken(m.root);
    ModsPack::Job::Totals totals;
    CHECK(Run(m, {m.one, m.two}, true, {}, &totals) == ModsPack::Error::none && totals.shared == 5 && totals.failed == 0 && AllThere(m));
    CHECK(Stored(m.root).size() == 2 && totals.before - totals.after == before - Taken(m.root));
    const std::uint64_t saved = before - Taken(m.root);
    CHECK(guess.all.possible > saved / 10 * 9 && guess.all.possible < saved / 10 * 11);
    CHECK(Load(m.one + "/" + Packed::kMark).size() > 200); // (it says now that there are shared ones)
    std::puts("mods compressed by an earlier build: moved into the shared folder");

    // A shared file that is not there or damaged: read as an error, never as other bytes; unpacking leaves the name and
    // does the rest; the next one that has the content, in any mod, makes it whole again.
    const std::string song = Packed_(m.other).at(0).shared;
    const Bytes good = Load(song);
    for (const int how : {0, 1, 2}) {
        const Mods_ here = m;
        if (how == 0) fs::remove(song);
        else if (how == 1) Save(song, Bytes(good.begin(), good.end() - 3));
        else {
            Bytes bad = good;
            bad[5000] ^= 1;
            Save(song, bad);
        }
        const auto entry = Packed_(m.other).at(0);
        const ModsPack::Content content(entry);
        Bytes data(entry.size);
        CHECK((how == 0) == (entry.held == 0) && (!content || !content.Read(data.data(), data.size(), 0)));
        CHECK(Run(m, {m.other}, false) == ModsPack::Error::write && fs::exists(entry.Path()) && Packed::Marked(m.other));
        CHECK(Run(m, {m.other}, true) != ModsPack::Error::none || how != 0 || fs::exists(entry.Path()));
        Save(m.other + "/romfs/music/song.bfstm", m.was_other.at("/romfs/music/song.bfstm")); // copied in again
        CHECK(Run(m, {m.other}, true) == ModsPack::Error::none && AllThere(m) && Packed_(m.other).at(0).sum == entry.sum);
    }
    std::puts("a shared file missing, cut short, damaged: said, and whole again with the next copy");

    // What nobody names goes only when every folder was read.
    const std::string extra = Store(m.root).string() + "/" + Packed::Make(std::string(64, 'd'), 100), note = Store(m.root).string() + "/readme.txt";
    Save(extra, {1, 2, 3});
    Save(note, {1});
    const auto sweep = [&] { return ModsPack::Sweep(m.root); };
    const auto locked = m.two + "/romfs/Course";
    if (::geteuid() != 0) {
        fs::permissions(locked, fs::perms::none);
        CHECK(!sweep().complete && fs::exists(extra));
        fs::permissions(locked, fs::perms::owner_all);
    }
    fs::create_symlink("/nowhere/at/all", m.root + "/away");
    CHECK(!sweep().complete && fs::exists(extra));
    fs::remove(m.root + "/away");
    fs::rename(m.root, folder + "/unplugged");
    CHECK(!sweep().complete && fs::exists(extra));
    fs::create_directory(m.root);
    CHECK(!sweep().complete && fs::exists(extra)); // (empty: a drive that is not there)
    fs::remove(m.root);
    fs::rename(folder + "/unplugged", m.root);
    // A mod put aside by an install under way counts.
    fs::create_directories(ModTemp::Root(m.root) + "/job-0123456789abcdef/unpacked");
    for (const auto& mod : {m.one, m.two, m.other}) {
        const std::string aside = ModTemp::Root(m.root) + "/job-0123456789abcdef/unpacked/aside";
        fs::rename(mod, aside);
        ModsPack::Watcher stopped;
        stopped.stop = [] { return true; };
        CHECK(!ModsPack::Sweep(m.root, stopped).complete);
        const ModsPack::Swept swept = sweep();
        CHECK(swept.complete && Stored(m.root).size() == 3); // the two and the note
        fs::rename(aside, mod);
    }
    fs::remove_all(ModTemp::Root(m.root));
    CHECK(!fs::exists(extra) && fs::exists(note) && AllThere(m));
    // Removed: what only they had is gone, the note keeps its folder.
    fs::remove_all(m.two);
    CHECK(sweep().files == 0 && AllThere(m));
    fs::remove_all(m.one);
    CHECK(sweep().files == 1 && Seen(m.other) == m.was_other);
    fs::remove(note);
    fs::remove_all(m.other);
    CHECK(sweep().files == 1 && !fs::exists(Store(m.root)));
    std::puts("shared files nobody names: kept while a folder cannot be read, then removed");
}

static void Endings(const std::string& folder) {
    // Stopped after so many questions: every file is there in one form.
    for (const bool pack : {true, false}) {
        int stops = 0;
        for (int after = 1; after < 4000; after = after * 5 / 4 + 1) {
            Mods_ m = Setup(folder);
            if (!pack) CHECK(Run(m, {m.one, m.two}, true) == ModsPack::Error::none);
            std::atomic<int> asked{0};
            ModsPack::Watcher watch;
            watch.stop = [&] { return asked++ >= after; };
            const ModsPack::Error error = Run(m, {m.one, m.two}, pack, watch);
            CHECK(AllThere(m));
            if (error == ModsPack::Error::none) break;
            ++stops;
            if (stops % 4 == 0) CHECK(Run(m, {m.one, m.two}, pack) != ModsPack::Error::write && AllThere(m));
        }
        CHECK(stops > 5);
    }
    // Killed at the n-th step of each kind.
    int kills = 0;
    for (const bool pack : {true, false})
        for (const char* step : {"made", "compared", "stored", "named", "renamed", "replaced"})
            for (int nth = 1; nth <= 6; ++nth) {
                Mods_ m = Setup(folder);
                if (!pack) CHECK(Run(m, {m.one, m.two}, true) == ModsPack::Error::none);
                const pid_t child = fork();
                CHECK(child >= 0);
                if (child == 0) {
                    static std::atomic<int> seen{0};
                    ModsPack::Watcher watch;
                    watch.step = [&](const char* name) { if (std::strcmp(name, step) == 0 && ++seen == nth) ::_exit(9); };
                    (void)Run(m, {m.one, m.two}, pack, watch);
                    ::_exit(0);
                }
                int status = 0;
                CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && (WEXITSTATUS(status) == 9 || WEXITSTATUS(status) == 0));
                kills += WEXITSTATUS(status) == 9;
                CHECK(AllThere(m));
                ModTemp::CleanAll(m.root); // the next start
                CHECK(!fs::exists(ModTemp::Root(m.root)) && AllThere(m));
                CHECK(Run(m, {m.one, m.two}, pack) != ModsPack::Error::write && AllThere(m));
                for (const auto& entry : List_({m.one, m.two})) CHECK(!entry.stale);
            }
    CHECK(kills > 25);
    std::printf("stopped at many points, killed %d times: every file whole, seen once\n", kills);

    // A mod updated or removed while it is being compressed: the new one is not touched.
    Mods_ m = Setup(folder);
    ModsPack::Watcher watch;
    std::atomic<bool> once{false};
    const Bytes update = Half(1'500'000);
    watch.step = [&](const char* name) {
        if (std::strcmp(name, "compared") != 0 || once.exchange(true)) return;
        const std::lock_guard tree(ModTemp::TreeLock());
        fs::rename(m.one, folder + "/gone");
        Save(m.one + "/romfs/Course/a.szs", update);
    };
    (void)Run(m, {m.one}, true, watch);
    const Tree now = Seen(m.one);
    CHECK(now.at("/romfs/Course/a.szs") == update);
    std::puts("a mod updated meanwhile");
}

// Not a check: ratio and speed of the levels on data like the mods', for the choice of kLevel.
static void Levels(const std::string& file) {
    const Bytes plain = Load(file);
    for (const int level : {3, 6, 9, 12, 15, 19}) {
        Packed::Writer writer(level);
        std::uint64_t made = 0;
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t at = 0; at < plain.size(); at += Packed::kFrame)
            made += writer.Frame(plain.data() + at, std::min(Packed::kFrame, plain.size() - at), {});
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("level %2d: %5.1f %%, %6.1f MB/s on one core\n", level, 100.0 * static_cast<double>(made) / static_cast<double>(plain.size()),
                    static_cast<double>(plain.size()) / 1e6 / seconds);
    }
}

// Room, as a drive of a fixed size would have it: what is free besides the files there were.
static void Room(const std::string& folder) {
    const auto taken = [&] {
        std::uint64_t bytes = 0;
        std::error_code error;
        for (fs::recursive_directory_iterator at(folder, error), end; !error && at != end; at.increment(error)) {
            std::error_code gone;
            if (const auto size = at->is_regular_file(gone) ? at->file_size(gone) : 0; !gone) bytes += size;
        }
        return bytes;
    };
    struct Case {
        std::uint64_t room;
        ModsPack::Error error;
        bool any;
    };
    // One has files of 1.5 MB, 900 kB, 700 and 300 kB (these two get no smaller).
    for (const Case& now : {Case{50'000'000, ModsPack::Error::none, true},      // enough for all at once
                            Case{1'600'000, ModsPack::Error::none, true},       // for the largest: one after the other
                            Case{1'000'000, ModsPack::Error::none, true},       // not for it at first: the smaller ones make room
                            Case{250'000, ModsPack::Error::no_space, false}}) { // for none
        Mods_ m = Setup(folder);
        const std::uint64_t most = taken() + now.room;
        std::uint64_t peak = 0;
        std::mutex lock;
        free_room = [&, most] {
            const std::uint64_t used = taken();
            const std::lock_guard held(lock);
            peak = std::max(peak, used);
            return used < most ? most - used : 0;
        };
        ModsPack::Watcher watch;
        watch.step = [&](const char*) { (void)free_room(); };
        ModsPack::Job::Totals totals;
        const ModsPack::Error error = Run(m, {m.one}, true, watch, &totals);
        CHECK(error == now.error && AllThere(m) && (totals.files != 0) == now.any && peak <= most);
        CHECK((totals.left != 0) == (error == ModsPack::Error::no_space) && (totals.left == 0 || totals.missing == 50'000));
        if (error != ModsPack::Error::none) continue;
        CHECK(!Packed_(m.one).empty());
        // And back: with too little, as many as fit.
        const std::uint64_t small = taken() + 1'000'000;
        free_room = [&, small] { return small - std::min(small, taken()); };
        CHECK(Run(m, {m.one}, false, {}, &totals) == ModsPack::Error::no_space && totals.files != 0 && totals.left != 0 && AllThere(m));
        CHECK(Packed::Marked(m.one));
        free_room = {};
        CHECK(Run(m, {m.one}, false) == ModsPack::Error::none && AllThere(m) && Packed_(m.one).empty());
    }
    free_room = {};
    std::puts("room for all, for one at a time, for the smaller ones first, for none");
}

// What a file manager shows beside compressed mods and games made one file (elsewhere_note.h).
static void Notes(const std::string& work) {
    namespace Note = Eden::ElsewhereNote;
    const std::string mods = work + "/notes/mods", game = mods + "/0100ABCD0000F000", roms = work + "/notes/roms", shared = work + "/notes/mods-shared";
    for (const char* mod : {"/One", "/Two"}) fs::create_directories(game + mod + "/romfs");
    fs::create_directories(roms), fs::create_directories(shared);
    const std::string mark = game + "/One/" + Eden::Packed::kMark;
    std::ofstream(mark) << "x";
    const auto there = [](const std::string& folder, const char* name) { return fs::exists(folder + "/" + name); };
    const std::vector<std::string> folders{game + "/One", game + "/Two"};
    Note::Compressed(mods, folders);
    CHECK(there(game, Note::kMods) && there(game + "/One", Note::kMods) && !there(game + "/Two", Note::kMods) && !there(mods, Note::kMods) && there(shared, Note::kShared));
    const auto time = fs::last_write_time(game + "/" + Note::kMods);
    Note::Compressed(mods, folders); // (not written again)
    CHECK(fs::last_write_time(game + "/" + Note::kMods) == time);
    fs::remove(mark);
    Note::Compressed(mods, folders);
    CHECK(!there(game, Note::kMods) && !there(game + "/One", Note::kMods));
    std::ofstream(game + "/" + Note::kMods) << "x"; // the last mod was removed
    Note::Compressed(mods, {});
    CHECK(!there(game, Note::kMods));
    CHECK(Eden::ModsPack::Sweep(mods).complete && !fs::exists(shared)); // the note alone does not keep the folder
    Note::Games({roms + "/A game.nup"}, {roms});
    CHECK(there(roms, Note::kGames) && fs::file_size(roms + "/" + Note::kGames) == Note::kGamesText.size() + 13);
    Note::Games({}, {roms});
    CHECK(!there(roms, Note::kGames));
    fs::remove_all(work + "/notes");
}

int main(int count, char** arguments) {
    CHECK(count >= 2);
    if (count > 2) return Levels(arguments[2]), 0;
    const std::string folder = arguments[1];
    Files(folder);
    Packing(folder + "/a");
    Shared(folder + "/s");
    for (const unsigned some : {8u, 1u}) batch = some, Endings(folder + "/b");
    Room(folder + "/r");
    Notes(folder);
    if (const char* small = std::getenv("SMALL_STORAGE")) { // (a storage with less than 256 MB free)
        const Mods_ m = Setup(std::string(small) + "/c");
        CHECK(Run(m, {m.one}, true) == ModsPack::Error::no_space && Packed_(m.one).empty() && AllThere(m));
        std::puts("too little space: refused");
    }
    std::puts("mods_pack PASS");
    return 0;
}
