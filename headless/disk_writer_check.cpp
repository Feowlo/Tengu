// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for disk_writer.h with the real page helper (page_helper/file_writer.h), started as the console's loader
// starts it: files from several threads, wrong paths, the connection cut or the helper killed anywhere, no loader; and
// mods compressed and unpacked through it. Run by tools/check-disk-writer.sh.
#include "loader_standin.h"
#include "mods_pack.h"

#include <filesystem>
#include <fstream>
#include <random>

namespace fs = std::filesystem;
using namespace Eden;
#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))

using Bytes = std::vector<char>;
static Bytes Some(std::size_t size, unsigned seed, int range = 256) {
    std::mt19937 dice(seed);
    Bytes out(size);
    for (std::size_t i = 0; i < size; ++i) out[i] = static_cast<char>(i % 3 ? dice() % static_cast<unsigned>(range) : i / 900);
    return out;
}
static Bytes Load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void Save(const fs::path& path, const Bytes& data) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
}
static std::string place, program;

static Disk::WriterSetup Setup(int port, std::function<bool()> stopping = {}) {
    return {program, port, place, place + "/roms", std::move(stopping)};
}
// As mods_pack.h and nup_slim.h make a file: again without the helper when it was lost.
static bool Make(const std::string& path, Disk::Writers* helper, const Bytes& data, int* tries = nullptr) {
    for (;;) {
        if (tries) ++*tries;
        Disk::BlockWriter out(path, helper);
        const std::size_t half = data.size() / 2;
        if (out && out.Write(data.data(), half) && out.Sync() && out.Write(data.data() + half, data.size() - half) &&
            out.WriteAt(0, data.data(), std::min<std::size_t>(data.size(), 100)) && out.Close())
            return true;
        if (!out.lost()) return false;
    }
}

static void Files(LoaderStandIn& loader, const std::string& job) {
    const std::string part = place + "/roms/sub/a game.nup.slim.part";
    fs::create_directories(place + "/roms/sub");
    {
        Disk::Writers helper(Setup(loader.port));
        std::vector<std::thread> threads;
        std::atomic<int> wrong{0};
        for (int t = 0; t < 5; ++t)
            threads.emplace_back([&, t] {
                for (int i = 0; i < 6; ++i) {
                    const std::string path = i == 5 && t == 0 ? part : job + "/file-" + std::to_string(t * 10 + i);
                    const Bytes data = Some(static_cast<std::size_t>(i == 0 ? 0 : i == 1 ? 1 : 9'000'001 / i), static_cast<unsigned>(t * 10 + i));
                    if (!Make(path, &helper, data) || Load(path) != data) ++wrong;
                }
            });
        for (auto& thread : threads) thread.join();
        CHECK(wrong == 0 && helper.on() && helper.by_app.bytes() == 0 && helper.by_helper.bytes() > 50'000'000);
        CHECK(loader.started == 1);
        // As the app makes files: its own, its mode; read, renamed and removed by it.
        struct stat info {}, own {};
        Save(place + "/own", {});
        CHECK(::stat(part.c_str(), &info) == 0 && ::stat((place + "/own").c_str(), &own) == 0 && info.st_uid == own.st_uid && info.st_mode == own.st_mode);
        // Left in the middle: the others go on.
        {
            Disk::BlockWriter left(job + "/file-900", &helper);
            const Bytes data = Some(5'000'000, 1);
            CHECK(left.Write(data.data(), data.size()));
        }
        CHECK(Make(job + "/file-901", &helper, Some(100, 2)) && helper.on());
        std::printf("the helper: %s\n", helper.by_helper.Text().c_str());
    }
    CHECK(loader.Gone(2000)); // with the job
    std::puts("files from five threads, one left in the middle");
}

// Several helpers: a large file's blocks go to all of them, small files to one each; one of them lost is all lost.
static void Several(LoaderStandIn& loader, const std::string& job) {
    CHECK(loader.Gone(2000));
    const Bytes large = Some(31'000'003, 70), small = Some(700'000, 71);
    const int before = loader.started;
    const auto make = [&](Disk::Writers& writers) {
        for (;;) {
            Disk::BlockWriter out(job + "/file-800", &writers, true);
            if (out && out.Write(large.data(), 9'000'001) && out.Write(large.data() + 9'000'001, large.size() - 9'000'001) &&
                out.WriteAt(5, large.data() + 5, 9) && out.Sync() && out.WriteAt(0, large.data(), 40) && out.Close())
                break;
            CHECK(out.lost());
        }
        CHECK(Load(job + "/file-800") == large);
        // Many asked for at once, then waited for.
        std::vector<std::unique_ptr<Disk::BlockWriter>> outs;
        for (int i = 0; i < 40; ++i) {
            outs.push_back(std::make_unique<Disk::BlockWriter>(job + "/file-" + std::to_string(810 + i), &writers));
            (void)(outs.back()->Write(small.data(), small.size()) && outs.back()->Shut());
        }
        int well = 0;
        for (int i = 0; i < 40; ++i) {
            const bool closed = outs[static_cast<std::size_t>(i)]->Close();
            well += closed;
            CHECK(closed ? Load(job + "/file-" + std::to_string(810 + i)) == small : outs[static_cast<std::size_t>(i)]->lost());
        }
        return well;
    };
    {
        Disk::Writers writers(Setup(loader.port), 3);
        CHECK(make(writers) == 40 && writers.on() && loader.started == before + 3 && writers.by_app.bytes() == 0);
    }
    CHECK(loader.Gone(3000));
    for (const long at : {40'000l, 5'000'000l, 11'000'000l, 14'000'000l}) {
        loader.to_helper = at;
        Disk::Writers writers(Setup(loader.port), 3);
        (void)make(writers);
        CHECK(!writers.on());
    }
    loader.to_helper = LoaderStandIn::kNever;
    CHECK(loader.Gone(3000));
    std::puts("three helpers: a large file in turns, forty small ones at once; and with one of them lost");
}

static void Refused(LoaderStandIn& loader, const std::string& job) {
    const std::string there = place + "/mod-downloads/job-0123456789abcdef";
    CHECK(job == there);
    CHECK(files_allowed(place.c_str(), "/g", (there + "/file-1").c_str()) && files_allowed(place.c_str(), "/g", "/g/x/a.nup.slim.part") &&
          files_allowed(place.c_str(), "/g", "/g/x/a.nup.join.part"));
    for (const std::string& yes : {there + "/unpacked/0/romfs/a.bin", there + "/shared/x.tzs", std::string("/g/games/a.nsp.move.part"), std::string("/g/a b.move.part/romfs/c")})
        CHECK(files_allowed(place.c_str(), "/g", yes.c_str()));
    for (const std::string& no : {there + "/unpacked/0/", there + "/unpacked/journal.txt", there + "/unpacked/old-0/a", there + "/shared/", there + "/unpacked/0/../../x",
                                  std::string("/g/.move.part"), std::string("/g/x/.move.part/a"), std::string("/g/a.move.partial"), std::string("/g/a.move.part/../b"), std::string("/h/a.move.part")})
        CHECK(!files_allowed(place.c_str(), "/g", no.c_str()));
    for (const std::string& no : {there + "/file-", there + "/file-1x", there + "/file-1/2", there + "/other", place + "/mod-downloads/job-0123456789abcde/file-1",
                                  place + "/mod-downloads/job-0123456789abcdef0/file-1", place + "/mods-shared/x.tzs", place + "/mods/x", place + "/mod-downloads/../mods/x",
                                  there + "/../job-0123456789abcdef/file-1", there + "//file-1", place + "x/mod-downloads/job-0123456789abcdef/file-1",
                                  std::string("/g/a.nup"), std::string("/g/.nup.slim.part"), std::string("/g/.nup.join.part"), std::string("/g/a.nup.part"), std::string("/g/x/.nup.slim.part"), std::string("/g/../a.nup.slim.part"), std::string("/etc/passwd"),
                                  std::string("a.nup.slim.part"), std::string("/ga.nup.slim.part"), there + "/file-12345678901", std::string()})
        CHECK(!files_allowed(place.c_str(), "/g", no.c_str()));
    // The helper itself, asked for what the app never asks for: each refused, nothing changed, and the app goes on alone.
    const Bytes kept = Some(1000, 3);
    Save(place + "/precious", kept);
    Save(there + "/file-500", kept); // not empty
    Save(there + "/file-501", {});
    fs::create_hard_link(there + "/file-501", there + "/file-502");
    fs::create_symlink(place + "/precious", there + "/file-503");
    fs::create_directory(there + "/file-504");
    Save(there + "/file-505", {});
    fs::create_directory_symlink(there, place + "/mod-downloads/job-ffffffffffffffff");
    fs::create_directory_symlink("/tmp", place + "/roms/link");
    Save("/tmp/shrink-check.nup.slim.part", {});
    const auto inode = [](const std::string& path) {
        struct stat info {};
        return ::stat(path.c_str(), &info) == 0 ? static_cast<std::uint64_t>(info.st_ino) : 7;
    };
    const std::vector<std::pair<std::string, std::uint64_t>> wrong{
        {place + "/precious", inode(place + "/precious")}, {there + "/file-500", inode(there + "/file-500")}, {there + "/file-501", inode(there + "/file-501")},
        {there + "/file-503", inode(place + "/precious")}, {there + "/file-504", inode(there + "/file-504")}, {there + "/file-505", inode(there + "/file-505") + 1},
        {there + "/file-506", 7}, {place + "/mod-downloads/job-ffffffffffffffff/file-505", inode(there + "/file-505")},
        {place + "/roms/link/shrink-check.nup.slim.part", inode("/tmp/shrink-check.nup.slim.part")}, {there + "/../../precious", inode(place + "/precious")}};
    for (const auto& [path, number] : wrong) {
        Disk::Writers helper(Setup(loader.port));
        CHECK(helper.Ready());
        Disk::Helper& one = helper.lane(0);
        const std::uint32_t file = one.Open(path, number);
        CHECK(file != 0 && one.Write(file, "overwritten", 11, 0));
        if (one.Sync(file, 11, true)) std::fprintf(stderr, "FAIL written: %s\n", path.c_str()), std::exit(1);
        CHECK(!helper.on() && one.Open(there + "/file-505", inode(there + "/file-505")) == 0);
        CHECK(Make(there + "/file-600", &helper, kept) && Load(there + "/file-600") == kept && helper.by_app.bytes() >= kept.size());
    }
    CHECK(Load(place + "/precious") == kept && Load(there + "/file-500") == kept && fs::file_size(there + "/file-501") == 0 &&
          fs::file_size(there + "/file-505") == 0 && !fs::exists(there + "/file-506") && fs::file_size("/tmp/shrink-check.nup.slim.part") == 0);
    fs::remove("/tmp/shrink-check.nup.slim.part");
    fs::remove(place + "/roms/link");
    fs::remove(place + "/mod-downloads/job-ffffffffffffffff");
    CHECK(loader.Gone(2000));
    // The right one, to be sure that it is these that are wrong.
    Disk::Writers helper(Setup(loader.port));
    CHECK(helper.Ready());
    Disk::Helper& one = helper.lane(0);
    const std::uint32_t file = one.Open(there + "/file-505", inode(there + "/file-505"));
    CHECK(one.Write(file, "yes", 3, 0) && one.Sync(file, 3, true) && Load(there + "/file-505") == Bytes({'y', 'e', 's'}));
    // Folders it is not to be told.
    for (const std::string& root : {std::string("/a/../b"), std::string("relative"), std::string("/")}) {
        Disk::WriterSetup setup = Setup(loader.port);
        setup.place = root;
        Disk::Writers none(std::move(setup));
        CHECK(Make(there + "/file-601", &none, kept) && !none.on() && none.by_helper.bytes() == 0);
    }
    std::puts("wrong paths, links, files that are not new: refused");
}

static void Broken(LoaderStandIn& loader, const std::string& job) {
    const Bytes one = Some(3'000'000, 5), two = Some(2'500'000, 6);
    const auto both = [&](Disk::Writers& helper) {
        int tries[2] = {0, 0};
        bool well = false;
        std::thread other([&] { well = Make(job + "/file-701", &helper, two, &tries[1]); });
        CHECK(Make(job + "/file-700", &helper, one, &tries[0]));
        other.join();
        CHECK(well && Load(job + "/file-700") == one && Load(job + "/file-701") == two && tries[0] <= 2 && tries[1] <= 2);
    };
    long sent = 0, told = 0;
    {
        Disk::Writers helper(Setup(loader.port));
        both(helper);
        CHECK(helper.on());
    }
    CHECK(loader.Gone(2000));
    sent = loader.passed_helper, told = loader.passed_app;
    CHECK(sent > 5'500'000 && told >= 4 * 28);
    // Cut at many places of the beginning, then here and there; and all along the answers.
    const auto start = static_cast<long>(PAGE_FRAME_HEADER + FILES_MAGIC_SIZE + place.size() * 2 + 7 + FILES_HEADER * 2 + 100);
    int cuts = 0;
    for (long at = 0; at < sent; at += at < start ? 13 : 1'311'113) {
        loader.to_helper = at;
        Disk::Writers helper(Setup(loader.port));
        both(helper);
        CHECK(!helper.on());
        ++cuts;
    }
    loader.to_helper = LoaderStandIn::kNever;
    for (long at = 0; at < told; at += 13) {
        loader.to_app = at;
        Disk::Writers helper(Setup(loader.port));
        both(helper);
        CHECK(!helper.on());
        ++cuts;
    }
    loader.to_app = LoaderStandIn::kNever;
    CHECK(loader.Gone(2000));
    std::printf("the connection cut at %d places, two files under way: both whole\n", cuts);

    // Killed, and stopped for good, in the middle of a file.
    for (int i = 0; i < 5; ++i) {
        Disk::Writers helper(Setup(loader.port));
        Disk::BlockWriter out(job + "/file-710", &helper);
        const Bytes data = Some(30'000'000, 8);
        CHECK(out.Write(data.data(), 5'000'000) && helper.on());
        ::kill(loader.helper, SIGKILL);
        CHECK(!(out.Write(data.data(), data.size()) && out.Close()) && out.lost());
        CHECK(Make(job + "/file-710", &helper, data) && Load(job + "/file-710") == data);
    }
    // No loader; one that takes the program and does nothing, while the job is stopped.
    {
        Disk::Writers helper(Setup(1));
        both(helper);
        CHECK(!helper.on() && helper.by_helper.bytes() == 0 && helper.by_app.bytes() > 5'000'000);
        Disk::WriterSetup setup = Setup(loader.port);
        setup.program = "/nowhere";
        Disk::Writers none(std::move(setup));
        both(none);
    }
    loader.dead = true;
    {
        const auto began = std::chrono::steady_clock::now();
        Disk::Writers helper(Setup(loader.port, [&] { return std::chrono::steady_clock::now() - began > std::chrono::milliseconds(300); }));
        Disk::BlockWriter out(job + "/file-720", &helper);
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(2) && !helper.on());
    }
    loader.dead = false;
    CHECK(loader.Gone(2000));
    std::puts("the helper killed; no loader, a silent one: the app writes, a stop ends any wait");
}

using Tree = std::map<std::string, Bytes>;
static Tree Seen(const std::string& root, const std::vector<std::string>& mods) {
    Tree out;
    for (const ModsPack::Entry& entry : ModsPack::List(root, mods)) {
        if (entry.stale) continue;
        const ModsPack::Content from(entry);
        Bytes data(entry.size);
        CHECK(from && from.Read(data.data(), data.size(), 0));
        CHECK(out.emplace(entry.folder + "/" + entry.real, std::move(data)).second);
    }
    return out;
}
static void Mods_(LoaderStandIn& loader) {
    const std::string root = place + "/mods", one = root + "/0100ABCD0000F000/One", two = root + "/0100ABCD0000F000/Two";
    const Bytes shared = Some(2'000'000, 20, 90);
    for (int i = 0; i < 6; ++i) Save(one + "/romfs/a" + std::to_string(i) + ".szs", Some(1'500'000, 30 + static_cast<unsigned>(i), 90));
    Save(one + "/romfs/both.szs", shared);
    Save(two + "/romfs/both.szs", shared);
    const std::vector<std::string> mods{one, two};
    const Tree was = Seen(root, mods);
    int cut = 0;
    for (const long limit : {LoaderStandIn::kNever, 100l, 700'000l, 3'000'000l, 6'000'000l})
        for (const bool pack : {true, false}) {
            loader.to_helper = limit;
            Disk::Writers helper(Setup(loader.port));
            ModsPack::Job::Options options;
            options.level = 3;
            options.helper = &helper;
            ModsPack::Job job(root, mods, mods, options, {});
            CHECK((pack ? job.Pack() : job.Unpack()) == ModsPack::Error::none && job.totals().failed == 0 && Seen(root, mods) == was);
            CHECK((helper.by_app.bytes() > 0) == (limit != LoaderStandIn::kNever));
            cut += !helper.on();
            CHECK(fs::exists(root + "/../mods-shared") == pack && fs::exists(one + "/" + Packed::kMark) == pack);
        }
    loader.to_helper = LoaderStandIn::kNever;
    CHECK(cut == 8 && loader.Gone(2000));
    std::puts("mods compressed and unpacked by the helper, and with it lost on the way");
}

int main(int count, char** arguments) {
    CHECK(count == 3);
    program = arguments[1];
    place = arguments[2];
    fs::remove_all(place);
    const std::string job = place + "/mod-downloads/job-0123456789abcdef";
    fs::create_directories(job);
    LoaderStandIn loader(program, fs::file_size(program));
    Files(loader, job);
    Refused(loader, job);
    Broken(loader, job);
    Several(loader, job);
    // What is free: what this PC says, from the helper, also between two files; and nothing without a helper.
    {
        Disk::Writers helper(Setup(loader.port), 2);
        for (const bool games : {true, false}) {
            const auto told = helper.Room(games), here = Disk::FreeBytes(place);
            CHECK(told && here && std::max(*told, *here) - std::min(*told, *here) < (1ull << 30) && helper.on());
        }
        Disk::Writers none(Setup(1));
        CHECK(!none.Room(true) && !none.on());
        // The console's most stands for any amount, less than that is meant.
        CHECK(!Disk::Told(16ull << 30) && !Disk::Told(17ull << 30) && Disk::Told((16ull << 30) - 1) == (16ull << 30) - 1 && Disk::Told(0) == 0u);
    }
    fs::remove_all(place + "/mod-downloads");
    Mods_(loader);
    CHECK(::waitpid(-1, nullptr, WNOHANG) < 0); // none is left
    std::puts("disk_writer PASS");
    return 0;
}
