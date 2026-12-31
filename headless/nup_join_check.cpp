// SPDX-License-Identifier: GPL-3.0-or-later
// Host check for nup_join.h, nup_base_layout.h and nup_join_reader.h with made-up content and the emulator's own reader:
// a base with two updates joined and read back, members of every size read at random from several threads with nothing
// left on the disk, the base's program file put together again, an end at every step (a stop, a kill), a source that
// cannot be read or reads differently, no room, and an update taken out again.
#define EDEN_JOIN_OPENSSL
#include "nup_join_reader.h"

#include <sys/resource.h>
#include <sys/wait.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <atomic>
#include <thread>

#include "core/file_sys/vfs/vfs_vector.h"

#define CHECK(what) ((what) ? void() : (std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #what), std::exit(1)))
namespace fs = std::filesystem;
namespace Join = Eden::NupJoin;
namespace Base = Eden::NupBase;
using Join::Error;
using FileSys::NupContainer;

namespace {
constexpr std::uint64_t kTitle = 0x0100ABCD12340000;
constexpr std::uint32_t kOld = 1245184, kNew = 1507328;
std::string work;

std::mt19937_64 dice(11);
// kind 0: does not get smaller; 1: does; 2: a lot
std::string Made(std::size_t size, int kind) {
    std::string out(size, '\0');
    if (kind == 2) {
        for (std::size_t i = 0; i < size; i += 4096) std::memcpy(out.data() + i, &i, std::min<std::size_t>(sizeof(i), size - i));
        return out;
    }
    for (std::size_t i = 0; i < size; i += 8) {
        std::uint64_t word = dice();
        if (kind == 1) word &= 0x0F0F0F0F0F0F0F0Full;
        std::memcpy(out.data() + i, &word, std::min<std::size_t>(8, size - i));
    }
    return out;
}

// A file that reads from the disk, as the console's does.
class DiskFile final : public FileSys::VfsFile {
public:
    explicit DiskFile(const std::string& path) : path_(path), in_(::open(path.c_str(), O_RDONLY)), size_(fs::file_size(path)) {}
    std::string GetName() const override { return fs::path(path_).filename().string(); }
    std::size_t GetSize() const override { return size_; }
    bool Resize(std::size_t) override { return false; }
    FileSys::VirtualDir GetContainingDirectory() const override { return nullptr; }
    bool IsWritable() const override { return false; }
    bool IsReadable() const override { return true; }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        const ssize_t got = ::pread(in_.get(), data, length, static_cast<off_t>(offset));
        return got < 0 ? 0 : static_cast<std::size_t>(got);
    }
    std::size_t Write(const u8*, std::size_t, std::size_t) override { return 0; }
    bool Rename(std::string_view) override { return false; }

private:
    std::string path_;
    Eden::Disk::Handle in_;
    std::size_t size_;
};

using Files = std::map<std::string, std::string>;
// What a job hands over: parts made of files by path, and the base's program file around its own.
struct Made_ {
    Join::Game game;
    std::vector<std::string> data;
    std::string whole;
    long fail_at = -1;     // the read that fails
    bool restless = false; // every read of the same place gives something else
    std::atomic<long> reads = 0;

    std::uint32_t Add(const std::string& name, const std::string& content) {
        game.items.push_back({name, content.size()});
        data.push_back(content);
        return static_cast<std::uint32_t>(data.size() - 1);
    }
    Join::Tree Tree(const Files& files) {
        Join::Tree tree;
        for (const auto& [path, content] : files) {
            Join::Tree* at = &tree;
            std::size_t from = 0;
            for (std::size_t slash; (slash = path.find('/', from)) != std::string::npos; from = slash + 1) {
                const std::string name = path.substr(from, slash - from);
                const auto found = std::find_if(at->folders.begin(), at->folders.end(), [&](const Join::Tree& folder) { return folder.name == name; });
                at = found != at->folders.end() ? &*found : (at->folders.push_back({name, {}, {}}), &at->folders.back());
            }
            at->files.push_back(Add(path.substr(from), content));
        }
        return tree;
    }
    void Part(std::uint8_t kind, std::uint32_t version, const Files& exefs, const Files& romfs) {
        Join::Part part;
        part.kind = kind;
        part.title = kTitle;
        part.version = version;
        part.exefs = Tree(exefs);
        part.romfs = Tree(romfs);
        const std::string label = "v" + std::to_string(version);
        Join::AddMeta(part.meta, 4, label.data(), label.size());
        game.parts.push_back(std::move(part));
    }
    void Whole() {
        std::vector<Base::Place> places;
        whole = Made(3000, 0);
        const auto look = [&](std::uint32_t index) {
            if (data[index].empty()) return;
            whole.resize((whole.size() + 15) / 16 * 16);
            places.push_back({whole.size(), data[index].size()});
            whole += data[index];
        };
        Join::Walk(game.parts[0].exefs, look);
        whole += Made(700, 0);
        Join::Walk(game.parts[0].romfs, look);
        whole += Made(9000, 1);
        std::string rest;
        for (const Base::Piece& piece : Base::Pieces(whole.size(), places))
            if (piece.file == Base::Piece::kRest) rest += whole.substr(piece.at, piece.size);
        const std::string layout = Base::Write(whole.size(), places);
        const std::uint32_t one = Add(Base::kLayoutName, layout), two = Add(Base::kRestName, rest);
        game.parts[0].notes = {one, two};
    }
    void Ready() {
        game.read = [this](std::uint32_t item, void* to, std::size_t size, std::uint64_t offset) {
            if (reads++ == fail_at) return false;
            CHECK(offset + size <= data[item].size());
            std::memcpy(to, data[item].data() + offset, size);
            if (restless && size != 0) static_cast<char*>(to)[size / 2] = static_cast<char>(static_cast<char*>(to)[size / 2] + reads);
            return true;
        };
        const auto program = [this](void* to, std::size_t size, std::uint64_t offset) {
            CHECK(offset + size <= whole.size());
            std::memcpy(to, whole.data() + offset, size);
            return true;
        };
        game.beside = {{game.read, program}, {game.read, program}};
    }
};

void Fill(Made_& made, bool large) {
    const auto code = [](int version) {
        return Files{{"main", Made(700'000 + static_cast<std::size_t>(version), 1)}, {"main.npdm", Made(0x400, 0)}, {"rtld", Made(99, 0)}, {"sdk", std::string(5'000, 'x')}};
    };
    Files base{{"a/one", Made(300'000, 1)}, {"a/b/two", Made(1, 0)}, {"a/b/same", Made(70'000, 0)}, {"empty", ""}, {"exact", Made(Join::kFrame, 1)},
               {"above", Made(Join::kFrame + 1, 1)}, {"stays", Made(400'000, 0)}, {"gone later", Made(90'001, 1)}, {"z/big", Made(17'500'003, 1)},
               {"z/big raw", Made(18'000'001, 0)}, {"z/nine", Made(9'000'000, 1)}};
    if (large) base["z/over the old limit"] = Made((256u << 20) + 12'345, 2);
    Files old = base, fresh;
    old["a/one"] = Made(300'000, 1);
    old["a/new"] = base["a/b/same"]; // (the content of another)
    old["z/big"].at(17'000'000) ^= 1; // (of the same size)
    fresh = old;
    fresh.erase("gone later");
    fresh["a/b/three"] = Made(1234, 1);
    Files same_code = code(1);
    made.Part(0, 0, code(0), base);
    made.Part(1, kOld, same_code, old);
    same_code["main"] = Made(700'002, 1);
    made.Part(1, kNew, same_code, fresh);
    made.Whole();
    made.Ready();
}
FileSys::VirtualFile Open(const std::string& path) { return std::make_shared<DiskFile>(path); }
FileSys::VirtualFile Whole(const Made_& made) {
    return std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(made.whole.begin(), made.whole.end()), "base.nca");
}
std::size_t Entries(const std::string& folder) {
    return static_cast<std::size_t>(std::distance(fs::recursive_directory_iterator(folder), fs::recursive_directory_iterator{}));
}
Files Content(const FileSys::VirtualDir& dir, const std::string& at = {}) {
    Files out;
    for (const auto& file : dir->GetFiles()) {
        const auto bytes = file->ReadAllBytes();
        out[at + file->GetName()] = {bytes.begin(), bytes.end()};
    }
    for (const auto& folder : dir->GetSubdirectories()) out.merge(Content(folder, at + folder->GetName() + "/"));
    return out;
}
struct Seen {
    Files exefs, romfs;
    bool operator==(const Seen&) const = default;
};
Seen See(const std::string& path, std::uint32_t version) {
    NupContainer nup(Open(path));
    nup.ChooseUpdate(version);
    const auto program = nup.SelectProgram();
    CHECK(program);
    return {Content(program->exefs), Content(nup.GetMergedRomFSDir(nup.FindUpdatePackage()))};
}
} // namespace

int main(int count, char** arguments) {
    CHECK(count == 2);
    work = arguments[1];
    const std::string roms = work + "/roms", part = roms + "/a game.nup.join.part", cache = work + "/cache";
    fs::create_directories(roms);
    fs::create_directories(cache);
    ::setenv("XDG_CACHE_HOME", cache.c_str(), 1);
    ::setenv("XDG_DATA_HOME", cache.c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", cache.c_str(), 1);

    std::vector<Join::Stored> places;
    std::uint64_t size = 0;
    {
        Made_ made;
        Fill(made, true);
        Join::Watcher watch;
        std::uint64_t last = 0;
        watch.progress = [&](std::uint64_t done, std::uint64_t total) { CHECK(done >= last && done <= total); last = done; };
        CHECK(Join::Write(made.game, part, watch, nullptr, &places, &size) == Error::none && last == made.game.Bytes());
        CHECK(fs::file_size(part) == size && size <= Join::SizeBound(made.game) && Join::SameTables(made.game, places, part));
        std::uint64_t base = 0, all = 0;
        Join::Walk(made.game.parts[0].romfs, [&](std::uint32_t i) { base += made.data[i].size(); });
        for (const std::string& one : made.data) all += one.size();
        // (An update adds what it changed, and what gets smaller is.)
        CHECK(size < base - (250u << 20) + 40'000'000 && size < all / 6);
        last = 0;
        CHECK(Join::SameContent(made.game, places, Open(part), Whole(made), watch) == Error::none);
        CHECK(Entries(cache) == 0 || !fs::exists(cache + "/nup") || fs::is_empty(cache + "/nup"));

        // Each update in turn, none, and the newest: exactly its own tree.
        NupContainer nup(Open(part), 64u << 20, work + "/spill");
        for (const Join::Part& asked : made.game.parts) {
            const Seen seen = See(part, asked.version);
            Files exefs, romfs;
            const std::function<void(const Join::Tree&, const std::string&, Files&)> walk = [&](const Join::Tree& tree, const std::string& at, Files& to) {
                for (const std::uint32_t i : tree.files) to[at + made.game.items[i].name] = made.data[i];
                for (const Join::Tree& folder : tree.folders) walk(folder, at + folder.name + "/", to);
            };
            walk(asked.exefs, "", exefs);
            walk(asked.romfs, "", romfs);
            CHECK(seen.exefs == exefs && seen.romfs == romfs && seen.romfs.contains("gone later") == (asked.version != kNew));
        }
        std::puts("joined: the base and each update as they were, equal files once");

        // Members of every size read here and there from several threads, with nothing decoded to the disk; and by zstd alone.
        const auto romfs = nup.GetMergedRomFSDir(nup.FindUpdatePackage());
        std::vector<std::pair<FileSys::VirtualFile, const std::string*>> members;
        Join::Walk(made.game.parts[2].romfs, [&](std::uint32_t i) {
            const std::string& name = made.game.items[i].name;
            for (const auto& folder : {romfs, romfs->GetSubdirectory("a"), romfs->GetSubdirectory("z"), romfs->GetSubdirectory("a")->GetSubdirectory("b")})
                if (const auto file = folder->GetFile(name); file && file->GetSize() == made.data[i].size() && file->GetSize() != 0) members.emplace_back(file, &made.data[i]);
        });
        CHECK(members.size() >= 12);
        std::atomic<bool> wrong{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < 6; ++t)
            threads.emplace_back([&, t] {
                std::mt19937_64 own(static_cast<unsigned>(t) + 1);
                std::vector<u8> buffer(900'000);
                for (int i = 0; i < 600; ++i) {
                    const auto& [file, content] = members[own() % members.size()];
                    const std::size_t at = own() % content->size(), length = own() % buffer.size() + 1, there = std::min(length, content->size() - at);
                    if (file->Read(buffer.data(), length, at) != there || std::memcmp(buffer.data(), content->data() + at, there) != 0) wrong = true;
                }
            });
        for (std::thread& thread : threads) thread.join();
        CHECK(!wrong && !fs::exists(work + "/spill"));
        std::size_t framed = 0;
        for (std::size_t i = 0; i < places.size(); ++i) {
            if (places[i].codec == 0) continue;
            std::ifstream in(part, std::ios::binary);
            std::string packed(places[i].stored, '\0'), plain(places[i].size, '\0');
            in.seekg(static_cast<std::streamoff>(places[i].offset));
            in.read(packed.data(), static_cast<std::streamsize>(packed.size()));
            CHECK(ZSTD_decompress(plain.data(), plain.size(), packed.data(), packed.size()) == plain.size() && plain == made.data[i]);
            framed += plain.size() > Join::kFrame;
        }
        CHECK(framed >= 6);
        std::puts("members of every size read at random from six threads, nothing on the disk; plain zstd reads them too");

        // The base's program file, and places that lie over each other or outside.
        const auto program = Join::BaseProgram::Open(nup);
        CHECK(program && program->GetSize() == made.whole.size());
        const auto bytes = program->ReadAllBytes();
        CHECK(std::equal(bytes.begin(), bytes.end(), made.whole.begin(), made.whole.end(), [](u8 a, char b) { return a == static_cast<u8>(b); }));
        for (int i = 0; i < 300; ++i) {
            std::vector<u8> some(dice() % 70'000 + 1);
            const std::size_t at = dice() % made.whole.size(), there = std::min(some.size(), made.whole.size() - at);
            CHECK(program->Read(some.data(), some.size(), at) == there && std::memcmp(some.data(), made.whole.data() + at, there) == 0);
        }
        CHECK(Base::Pieces(100, {{10, 20}, {10, 20}, {25, 10}, {0, 5}}).size() == 5 && Base::Pieces(100, {{90, 20}}).empty() && Base::Pieces(100, {{~0ull, 2}}).empty());
        CHECK(Base::RestSize(Base::Pieces(100, {{10, 20}, {10, 20}, {25, 10}, {0, 5}})) == 70);
        std::puts("the base's program file put together again");

        // Damaged afterwards: seen when it is compared.
        for (const std::uint64_t at : {places[0].offset + 5, places.back().offset + 9, size - 3, std::uint64_t{140}}) {
            std::fstream out(part, std::ios::binary | std::ios::in | std::ios::out);
            out.seekg(static_cast<std::streamoff>(at));
            const char was = static_cast<char>(out.get());
            const auto put = [&](char c) { out.seekp(static_cast<std::streamoff>(at)); out.put(c); out.flush(); };
            put(static_cast<char>(was ^ 0x10));
            CHECK(!Join::SameTables(made.game, places, part) || Join::SameContent(made.game, places, Open(part), Whole(made), {}) != Error::none);
            put(was);
        }
        // Another original than the one it was made from.
        made.data[made.game.parts[1].romfs.folders[0].files[1]][100] ^= 1; // (a/one: its own content)
        CHECK(Join::SameContent(made.game, places, Open(part), Whole(made), {}) == Error::different);
        std::puts("damage and another original: seen");
        fs::remove(part);
    }

    // Ended at every step, a source that fails at each of its reads or never reads the same: nothing is left.
    Made_ made;
    Fill(made, false);
    int steps = 0;
    Join::Watcher count_steps;
    count_steps.step = [&](const char*) { ++steps; };
    CHECK(Join::Write(made.game, part, count_steps, nullptr, &places, &size) == Error::none && steps > 4);
    const long reads = made.reads;
    fs::remove(part);
    for (int stop = 0; stop < steps; ++stop) {
        int at = 0;
        std::atomic<bool> now = false;
        Join::Watcher watch;
        watch.step = [&](const char*) { if (at++ == stop) now = true; };
        watch.stop = [&] { return now.load(); };
        const Error error = Join::Write(made.game, part, watch, nullptr, &places, &size);
        CHECK((error == Error::cancelled && fs::is_empty(roms)) || (stop == steps - 1 && error == Error::none));
        fs::remove(part);
    }
    for (long fail = 0; fail < reads; fail += 1 + reads / 40) {
        made.reads = 0;
        made.fail_at = fail;
        CHECK(Join::Write(made.game, part, {}, nullptr, &places, &size) == Error::read && fs::is_empty(roms));
    }
    made.fail_at = -1;
    made.restless = true;
    {
        const Error error = Join::Write(made.game, part, {}, nullptr, &places, &size);
        CHECK(error == Error::read || (error == Error::none && Join::SameContent(made.game, places, Open(part), Whole(made), {}) != Error::none));
        fs::remove(part);
    }
    made.restless = false;
    // Killed: only the part is left, under its own ending.
    for (int stop = 0; stop < steps; stop += 2) {
        const pid_t child = ::fork();
        if (child == 0) {
            int at = 0;
            Join::Watcher watch;
            watch.threads = 1;
            watch.step = [&](const char*) { if (at++ == stop) ::kill(::getpid(), SIGKILL); };
            (void)Join::Write(made.game, part, watch, nullptr, &places, &size);
            ::_exit(0);
        }
        int state = 0;
        CHECK(::waitpid(child, &state, 0) == child && WIFSIGNALED(state));
        for (const auto& entry : fs::directory_iterator(roms)) CHECK(entry.path().string().ends_with(".nup.join.part"));
        fs::remove(part);
    }
    // The storage is full in the middle.
    if (const pid_t child = ::fork(); child == 0) {
        rlimit limit{20u << 20, 20u << 20};
        ::setrlimit(RLIMIT_FSIZE, &limit);
        ::signal(SIGXFSZ, SIG_IGN);
        const Error error = Join::Write(made.game, part, {}, nullptr, &places, &size);
        ::_exit(error == Error::write && fs::is_empty(roms) ? 0 : 1);
    } else {
        int state = 0;
        CHECK(::waitpid(child, &state, 0) == child && WIFEXITED(state) && WEXITSTATUS(state) == 0);
    }
    std::puts("ended at every step, unreadable, unsteady, full: nothing left, or only the part");

    // An update taken out: the file without it is what it would be without it from the start; the rest as it was.
    const std::string path = roms + "/a game.nup";
    CHECK(Join::Write(made.game, part, {}, nullptr, &places, &size) == Error::none);
    fs::rename(part, path);
    const Seen bare = See(path, 0), old = See(path, kOld), fresh = See(path, kNew);
    const auto held = Join::Updates(path);
    CHECK(held.size() == 2 && held[0].version == kNew && held[1].version == kOld && held[0].frees > 0 && held[1].frees > 0 && held[1].frees < 1'000'000);
    CHECK(Join::Remove(path, 7) == Error::nothing);
    steps = 0;
    fs::copy_file(path, work + "/kept");
    const auto restore = [&] { fs::copy_file(work + "/kept", path, fs::copy_options::overwrite_existing); };
    CHECK(Join::Remove(path, kOld, count_steps) == Error::none);
    CHECK(fs::file_size(path) <= size - held[1].frees + 4096 && See(path, 0) == bare && See(path, kNew) == fresh && Join::Updates(path).size() == 1);
    {
        NupContainer nup(Open(path));
        CHECK(nup.IsJoined() && nup.HoldsVersions());
        const auto program = Join::BaseProgram::Open(nup);
        CHECK(program);
        const auto bytes = program->ReadAllBytes();
        CHECK(std::string(bytes.begin(), bytes.end()) == made.whole);
        nup.ChooseUpdate(kOld);
        CHECK(nup.UpdateMissing() && !nup.SelectProgram());
    }
    CHECK(Join::Remove(path, kNew) == Error::nothing); // the last one stays
    restore();
    CHECK(Join::Remove(path, kNew) == Error::none && See(path, 0) == bare && See(path, kOld) == old);
    for (int stop = 0; stop < steps; ++stop) {
        restore();
        int at = 0;
        std::atomic<bool> now = false;
        Join::Watcher watch;
        watch.step = [&](const char*) { if (at++ == stop) now = true; };
        watch.stop = [&] { return now.load(); };
        const Error error = Join::Remove(path, kOld, watch);
        CHECK(error == Error::none ? stop >= steps - 1 : error == Error::cancelled && fs::file_size(path) == size && See(path, kOld) == old);
        CHECK(!fs::exists(part));
    }
    restore();
    {
        Join::Watcher watch;
        watch.step = [&](const char* step) { if (std::string{step} == "written") fs::resize_file(path, size + 1); };
        CHECK(Join::Remove(path, kOld, watch) != Error::none && !fs::exists(part));
    }
    std::puts("an update taken out: the others and the base as they were, also when it is ended");

    std::puts("nup_join PASS");
    return 0;
}
