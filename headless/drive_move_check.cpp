// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of headless/drive_move.h. Every call that changes a drive is counted (the linker's --wrap): the app is
// killed before each of them, each fails once, and the drive is gone from each of them on. After that and a sweep, what
// was moved has to be whole in one of the two places, and what was there before still there or replaced by all of it.
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "drive_move.h"

namespace DM = Eden::DriveMove;
namespace MT = Eden::ModTemp;
namespace Packed = Eden::Packed;
namespace fs = std::filesystem;
using DM::Error;

static std::string doing;
#define CHECK(what)                                                                                  \
    do {                                                                                             \
        if (!(what)) {                                                                               \
            std::fprintf(stderr, "FAILED line %d: %s\n  %s\n", __LINE__, #what, doing.c_str());      \
            std::_Exit(1);                                                                           \
        }                                                                                            \
    } while (0)

// ---- the drive's faults ----

enum class Fault { none, kill, once, gone, full };
static Fault fault = Fault::none;
static int fault_at = 0, calls = 0;
static bool removes_first = false; // exFAT: a rename over a file deletes that first
static bool two_devices = false;   // rename between in/ and usb/ is refused
static bool no_sync = false;       // the drive does not say that something is on the disk
static std::set<int> overs;        // the calls that were a rename over a file
static std::atomic<int> bad_read{-1};

// True: this call fails.
static bool Faulty(bool writes = false) {
    const int now = calls++;
    if (fault == Fault::kill && now == fault_at) ::raise(SIGKILL);
    const bool fails = fault == Fault::once ? now == fault_at : fault == Fault::gone ? now >= fault_at : fault == Fault::full && writes;
    if (fails) errno = fault == Fault::full ? ENOSPC : EIO;
    return fails;
}
extern "C" {
int __real_rename(const char*, const char*);
int __real_unlink(const char*);
int __real_rmdir(const char*);
int __real_mkdir(const char*, mode_t);
int __real_ftruncate(int, off_t);
ssize_t __real_write(int, const void*, size_t);
ssize_t __real_pwrite(int, const void*, size_t, off_t);
ssize_t __real_pread(int, void*, size_t, off_t);
int __real_open(const char*, int, ...);

int __wrap_rename(const char* from, const char* to) {
    struct stat info {};
    if (::stat(to, &info) == 0 && S_ISREG(info.st_mode)) {
        overs.insert(calls);
        if (removes_first && fault == Fault::kill && calls == fault_at) __real_unlink(to);
    }
    if (Faulty()) return -1;
    if (two_devices && (std::string_view{from}.find("/usb/") == std::string_view::npos) != (std::string_view{to}.find("/usb/") == std::string_view::npos))
        return errno = EXDEV, -1;
    return __real_rename(from, to);
}
int __wrap_unlink(const char* path) { return Faulty() ? -1 : __real_unlink(path); }
int __wrap_rmdir(const char* path) { return Faulty() ? -1 : __real_rmdir(path); }
int __wrap_mkdir(const char* path, mode_t mode) { return Faulty() ? -1 : __real_mkdir(path, mode); }
int __wrap_fsync(int) { return Faulty() || no_sync ? -1 : 0; } // (counted only: thousands of real ones take minutes)
int __wrap_ftruncate(int fd, off_t size) { return Faulty() ? -1 : __real_ftruncate(fd, size); }
ssize_t __wrap_write(int fd, const void* data, size_t size) {
    if (!Faulty(true)) return __real_write(fd, data, size);
    const int error = errno;
    (void)!__real_write(fd, data, size / 2); // (some of it may have arrived)
    return errno = error, -1;
}
ssize_t __wrap_pwrite(int fd, const void* data, size_t size, off_t at) {
    if (!Faulty(true)) return __real_pwrite(fd, data, size, at);
    const int error = errno;
    (void)!__real_pwrite(fd, data, size / 2, at); // (some of it may have arrived)
    return errno = error, -1;
}
ssize_t __wrap_pread(int fd, void* data, size_t size, off_t at) {
    if (bad_read >= 0 && bad_read-- == 0) return errno = EIO, -1;
    return __real_pread(fd, data, size, at);
}
int __wrap_open(const char* path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    const int mode = (flags & O_CREAT) != 0 ? va_arg(more, int) : 0;
    va_end(more);
    if ((flags & O_CREAT) != 0 && Faulty()) return -1;
    return __real_open(path, flags, mode);
}
}

// ---- files ----

using Tree = std::map<std::string, std::string>; // path -> content ("/": a folder); a file is {"": content}
static std::string read(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    std::string text(in ? static_cast<std::size_t>(in.tellg()) : 0, '\0');
    in.seekg(0).read(text.data(), static_cast<std::streamsize>(text.size()));
    return text;
}
static void write(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
static std::string noise(std::size_t size, unsigned seed) {
    std::string text(size, '\0');
    for (char& c : text) c = static_cast<char>((seed = seed * 1103515245 + 12345) >> 16);
    return text;
}
static Tree tree(const std::string& root) {
    Tree found;
    if (fs::is_regular_file(root)) return {{"", read(root)}};
    if (!fs::exists(root)) return found;
    found["/"] = "/";
    for (const auto& entry : fs::recursive_directory_iterator(root))
        found[entry.path().string().substr(root.size() + 1)] = entry.is_directory() ? "/" : read(entry.path().string());
    return found;
}

static std::string work; // in/ and usb/, each with games/, mods/, ..
static const std::string kSum(64, 'a'), kOther(64, 'b');
static const std::string kTitle = "0100ABCD0000F000";

struct Case {
    const char* name;
    DM::Item item;
    bool replaces = false, compressed = false, always_copy = true;
};
static std::string in(const std::string& path) { return work + "/in/" + path; }
static std::string usb(const std::string& path) { return work + "/usb/" + path; }

static void folder(const std::string& at, unsigned seed) {
    write(at + "/exefs/main", noise(9000, seed));
    write(at + "/romfs/a/b/deep.bin", noise(333, seed + 1));
    write(at + "/romfs/empty", "");
    for (int i = 0; i < 3; ++i) write(at + "/romfs/many/" + std::to_string(i), noise(40 + i, seed + 2 + i));
    fs::create_directories(at + "/romfs/nothing");
}
static void fresh(const Case& c) {
    fs::remove_all(work);
    for (const char* place : {"games", "mods"}) fs::create_directories(in(place)), fs::create_directories(usb(place));
    write(usb("games/another.nsp"), "the player's");
    write(in("mods/" + kTitle + "/Own mod/romfs/x"), "the player's");
    if (!c.item.tree) write(c.item.from, noise(70001, 7));
    else folder(c.item.from, 7);
    if (c.replaces && !c.item.tree) write(c.item.to, "the old one");
    if (c.replaces && c.item.tree) folder(c.item.to, 99), write(c.item.to + "/only the old one has it", "old");
    if (!c.compressed) return;
    write(c.item.from + "/" + Packed::kMark, "yes");
    write(c.item.from + "/romfs/" + Packed::Make("big.arc", 1000, kSum), "names it");
    write(c.item.from + "/romfs/" + Packed::Make("big2.arc", 2000, kOther), "names it");
    write(in("mods-shared/") + Packed::Make(kSum, 1000), noise(500, 70));
    write(in("mods-shared/") + Packed::Make(kOther, 2000), noise(900, 71));
    write(usb("mods-shared/") + Packed::Make(kOther, 2000), "half"); // a damaged one
}
// The start of the app after a stop.
static void sweep() {
    for (const auto& side : {in(""), usb("")}) {
        (void)DM::Sweep(side + "games");
        (void)DM::Sweep(side + "mods-shared");
        MT::CleanAll(side + "mods");
    }
}

struct Before {
    Tree source, target, shared;
};
static bool shared_there(const Before& before) {
    const Tree now = tree(usb("mods-shared"));
    return std::all_of(before.shared.begin(), before.shared.end(), [&](const auto& file) { return now.contains(file.first) && now.at(file.first) == file.second; });
}
static void judge(const Case& c, const Before& before, std::optional<Error> result) {
    const Tree source = tree(c.item.from), target = tree(c.item.to);
    const bool arrived = target == before.source && shared_there(before);
    CHECK(source == before.source || (source.empty() && arrived));
    CHECK(target == before.source || target == before.target);
    CHECK(target != before.source || arrived);
    CHECK(tree(in("mods-shared")) == before.shared);
    CHECK(read(usb("games/another.nsp")) == "the player's" && read(in("mods/" + kTitle + "/Own mod/romfs/x")) == "the player's");
    if (result == Error::none) CHECK(arrived && source.empty());
    else if (result == Error::left) CHECK(arrived && source == before.source);
    else if (result) CHECK(source == before.source && target == before.target);
    for (const auto& entry : fs::recursive_directory_iterator(work)) {
        const std::string name = entry.path().filename().string();
        if (name.find(".move.") != std::string::npos || name.ends_with(".ready") || name.starts_with("job-")) {
            std::fprintf(stderr, "left behind: %s\n", entry.path().c_str());
            CHECK(false);
        }
    }
}
static Before start(const Case& c, Fault what = Fault::none, int at = 0) {
    fresh(c);
    Before before{tree(c.item.from), tree(c.item.to), tree(in("mods-shared"))};
    fault = what, fault_at = at, calls = 0;
    return before;
}
static DM::Hooks hooks(const Case& c) {
    DM::Hooks made;
    made.always_copy = c.always_copy;
    return made;
}

static void every_call(const Case& c) {
    doing = c.name;
    Before before = start(c);
    const DM::Measured size = DM::Measure(c.item);
    CHECK(size.error == Error::none && size.files > 0 && size.bytes > 9000);
    std::uint64_t copied = 0, compared = 0;
    DM::Hooks plain = hooks(c);
    plain.progress = [&](bool comparing, std::uint64_t done, std::uint64_t total) {
        CHECK(total == size.bytes && done >= (comparing ? compared : copied));
        (comparing ? compared : copied) = done;
    };
    calls = 0;
    overs.clear();
    CHECK(DM::Move(c.item, plain) == Error::none);
    const int all = calls;
    const std::set<int> gaps = overs;
    CHECK(all > 1 && (!c.always_copy || (copied == size.bytes && compared == size.bytes)));
    judge(c, before, Error::none); // (nothing left without a sweep)
    CHECK(!fs::exists(in(MT::kFolder)) && !fs::exists(usb(MT::kFolder)));

    for (const bool gap : {false, true})
        for (int at = 0; at < all; ++at) {
            if (gap && !gaps.contains(at)) continue;
            doing = std::string(c.name) + ", killed at call " + std::to_string(at) + (gap ? " with the old one deleted" : "");
            before = start(c);
            const pid_t child = fork();
            CHECK(child >= 0);
            if (child == 0) {
                removes_first = gap;
                fault = Fault::kill, fault_at = at;
                (void)DM::Move(c.item, hooks(c));
                std::_Exit(3);
            }
            int status = 0;
            CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            sweep();
            judge(c, before, {});
        }
    for (const Fault what : {Fault::once, Fault::gone})
        for (int at = 0; at < all; ++at) {
            doing = std::string(c.name) + (what == Fault::once ? ", call failed: " : ", drive gone from call ") + std::to_string(at);
            before = start(c, what, at);
            const Error result = DM::Move(c.item, hooks(c));
            fault = Fault::none;
            sweep();
            judge(c, before, result);
        }
    if (c.always_copy) {
        doing = std::string(c.name) + ", drive full";
        before = start(c, Fault::full);
        const Error result = DM::Move(c.item, hooks(c));
        fault = Fault::none;
        CHECK(result == Error::no_space);
        judge(c, before, result);
        for (int at = 0, failed = 1; failed != 0; ++at) {
            doing = std::string(c.name) + ", read failed: " + std::to_string(at);
            before = start(c);
            bad_read = at;
            const Error read_result = DM::Move(c.item, hooks(c));
            failed = bad_read < 0;
            bad_read = -1;
            CHECK(read_result == (failed ? read_result : Error::none) && (!failed || read_result == Error::read || read_result == Error::write));
            judge(c, before, read_result);
        }
    }
    for (int at = 0;; ++at) {
        doing = std::string(c.name) + ", cancelled at question " + std::to_string(at);
        before = start(c);
        int asked = 0;
        DM::Hooks stopping = hooks(c);
        stopping.stop = [&] { return asked++ >= at; };
        const Error result = DM::Move(c.item, stopping);
        CHECK(result == (asked > at ? Error::cancelled : Error::none));
        judge(c, before, result); // (without a sweep)
        if (result == Error::none) break;
    }
    std::printf("  %s: %d calls\n", c.name, all);
}

// Something happens at a named step.
static void at_step(const Case& c, const char* step, const std::function<void()>& what, Error expected, bool source_same = true) {
    doing = std::string(c.name) + ", at " + step;
    Before before = start(c);
    DM::Hooks with = hooks(c);
    bool reached = false;
    with.step = [&](const char* name) {
        if (reached || std::string_view{name} != step) return;
        reached = true;
        what();
    };
    CHECK(DM::Move(c.item, with) == expected && reached);
    if (!source_same) before.source = tree(c.item.from);
    CHECK(!before.source.empty());
    if (expected == Error::taken) CHECK(read(c.item.to) == "new here" && fs::remove(c.item.to));
    judge(c, before, expected);
}
static void flip(const std::string& path) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekg(30);
    const char c = static_cast<char>(file.get() ^ 1);
    file.seekp(30);
    file.put(c);
    CHECK(file.good());
}
static std::string in_job(const std::string& path) {
    for (const auto& job : fs::directory_iterator(usb(MT::kFolder)))
        if (fs::exists(job.path().string() + "/" + path)) return job.path().string() + "/" + path;
    CHECK(false);
    return {};
}

static void names() {
    doing = "names";
    CHECK(DM::NameOk("/mnt/usb0/games/A game [0100][v0].nsp") && DM::NameOk("/a/Pokémon.nsp"));
    for (const char* bad : {"/a:b/c", "/a/b?", "/a/b*", "/a/b\"", "/a/<b", "/a/b>", "/a/b|c", "/a/b\\c", "/a/b\tc", "/a/b.", "/a/b ", "/a./b", "/a/../b"})
        CHECK(!DM::NameOk(bad));
    CHECK(!DM::NameOk("/" + std::string(256, 'a')));
    fs::remove_all(work);
    const std::string game = usb("games/a game.v1.nsp"), mod = usb("mods/Hat v1.2");
    write(game, "x"), write(usb("games/a game.v1 (2).nsp"), "x"), write(mod + "/x", "x");
    CHECK(DM::Taken(game) && DM::Taken(mod) && !DM::Taken(game + "x"));
    CHECK(DM::FreeName(game, false) == usb("games/a game.v1 (3).nsp"));
    CHECK(DM::FreeName(game, false, [&](const std::string& name) { return name == usb("games/a game.v1 (3).nsp"); }) == usb("games/a game.v1 (4).nsp"));
    CHECK(DM::FreeName(mod, true) == mod + " (2)" && DM::FreeName(usb("games.d/plain"), false) == usb("games.d/plain (2)"));
    DM::Item item{in("a"), game};
    CHECK(!DM::Choose(item, DM::Same::ask) && !DM::Choose(item, DM::Same::skip) && item.to == game && !item.overwrite);
    CHECK(DM::Choose(item, DM::Same::overwrite) && item.overwrite && item.to == game);
    item.overwrite = false;
    CHECK(DM::Choose(item, DM::Same::rename) && !item.overwrite && item.to == usb("games/a game.v1 (3).nsp"));
    CHECK(DM::Choose(item, DM::Same::ask)); // (free now)
}

static void refused(const Case& file, const Case& mod, const Case& compressed) {
    const auto expect = [](const Case& c, DM::Item item, Error expected) {
        const Tree before = tree(work);
        CHECK(DM::Move(item, hooks(c)) == expected && tree(work) == before);
    };
    doing = "refused";
    Case c = file;
    c.replaces = true;
    (void)start(c);
    expect(c, c.item, Error::taken);
    for (const char* bad : {"a:b.nsp", "a.nsp.move.part", "a.nsp.ready", "a "}) {
        DM::Item item = c.item;
        item.to = usb("games/") + bad;
        expect(c, item, Error::name);
    }
    DM::Item onto = c.item;
    onto.overwrite = true, onto.to = usb("games"); // a folder
    expect(c, onto, Error::taken);
    onto.to = onto.from;
    expect(c, onto, Error::same);
    fs::create_symlink(in("games"), usb("link"));
    onto.to = usb("link/") + fs::path(onto.from).filename().string();
    expect(c, onto, Error::same);
    onto.from = in("games/none.nsp"), onto.to = usb("games/none.nsp");
    expect(c, onto, Error::read);

    (void)start(mod);
    DM::Item inside = mod.item;
    inside.to_mods.clear(), inside.from_mods.clear();
    inside.to = inside.from + "/inside";
    expect(mod, inside, Error::same);
    inside.overwrite = true, inside.to = fs::path(inside.from).parent_path().string();
    expect(mod, inside, Error::same);
    fs::create_symlink("/etc/hostname", mod.item.from + "/romfs/link"); // never followed: said, not lost
    CHECK(DM::Move(mod.item, hooks(mod)) == Error::read && fs::exists(mod.item.from + "/exefs/main"));
    (void)start(mod);
    write(mod.item.from + "/romfs/what?", "x");
    expect(mod, mod.item, Error::name);
    (void)start(compressed);
    fs::remove(in("mods-shared/") + Packed::Make(kSum, 1000));
    CHECK(DM::Measure(compressed.item).error == Error::shared_missing);
    expect(compressed, compressed.item, Error::shared_missing);
}

static void large(const Case& file) {
    doing = "a large file";
    for (const std::size_t size : {DM::kBlock * 5 + 12345, DM::kBlock * 2, std::size_t{0}}) {
        (void)start(file);
        const std::string text = noise(size, 5);
        write(file.item.from, text);
        const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1000);
        fs::last_write_time(file.item.from, old);
        const auto time = fs::last_write_time(file.item.from);
        int threads = 0;
        DM::Hooks with = hooks(file);
        with.on_thread = [&] { ++threads; };
        CHECK(DM::Move(file.item, with) == Error::none && read(file.item.to) == text && !fs::exists(file.item.from));
        CHECK(fs::last_write_time(file.item.to) == time && threads == 2);
    }
    // More small files than are brought to the disk together.
    (void)start(file);
    for (int i = 0; i < 300; ++i) write(in("games/many/romfs/") + std::to_string(i), noise(static_cast<std::size_t>(i) * 31, static_cast<unsigned>(i)));
    const Tree many = tree(in("games/many"));
    CHECK(DM::Move({in("games/many"), usb("new/folder/many"), true}, hooks(file)) == Error::none && tree(usb("new/folder/many")) == many);
    CHECK(!fs::exists(in("games/many")));
}

int main(int, char** argv) {
    work = std::string(argv[1]) + "/drives";
    const std::string mods = in("mods"), to_mods = usb("mods"), title = "/" + kTitle;
    const Case file{"a file", {in("games/a.nsp"), usb("games/a.nsp")}};
    const Case mod{"a mod", {in("mods" + title + "/Hat"), usb("mods" + title + "/Hat"), true, mods, to_mods}};
    const auto over = [](Case c, const char* name) {
        c.name = name;
        c.replaces = c.item.overwrite = true;
        return c;
    };
    const auto renamed = [](Case c, const char* name) {
        c.name = name;
        c.always_copy = false;
        return c;
    };
    Case game{"a game's folder", {in("games/Game"), usb("games/Game"), true}};
    Case compressed = mod;
    compressed.name = "a compressed mod", compressed.compressed = true;
    names();
    for (const Case& c : {file, over(file, "a file over another"), game, over(game, "a game's folder over another"), mod, over(mod, "a mod over another"),
                          compressed, over(compressed, "a compressed mod over another"), renamed(file, "a file, same drive"),
                          renamed(over(file, ""), "a file over another, same drive"), renamed(over(game, ""), "a game's folder over another, same drive"),
                          renamed(mod, "a mod, same drive"), renamed(over(mod, ""), "a mod over another, same drive")})
        every_call(c);

    const std::string part = file.item.to + DM::kPart;
    at_step(file, "written", [&] { flip(part); }, Error::different);
    at_step(file, "written", [&] { fs::resize_file(part, 100); }, Error::different);
    at_step(over(file, "a file over another"), "written", [&] { flip(part); }, Error::different);
    at_step(mod, "written", [] { flip(in_job("unpacked/0/romfs/many/1")); }, Error::different);
    at_step(compressed, "written", [] { flip(in_job("shared/" + Packed::Make(kSum, 1000))); }, Error::different);
    at_step(file, "written", [&] { write(file.item.from, "another"); }, Error::changed, false);
    at_step(file, "written", [&] { flip(file.item.from); }, Error::changed, false); // (the size is the same)
    at_step(mod, "compared", [&] { write(mod.item.from + "/romfs/new", "x"); }, Error::changed, false);
    at_step(file, "compared", [&] { write(file.item.to, "new here"); }, Error::taken);
    // The new one has its place, but the drive does not say that this is on the disk: the source stays.
    for (const Case& c : {file, over(file, "a file over another"), game, over(game, "a game's folder over another"), mod, over(compressed, "a compressed mod over another")}) {
        at_step(c, "moved", [] { no_sync = true; }, Error::left);
        no_sync = false;
    }

    // One that looks like one drive and is none.
    two_devices = true;
    for (Case c : {renamed(file, "a file, rename refused"), renamed(over(game, ""), "a folder over another, rename refused"), renamed(mod, "a mod, rename refused")}) {
        doing = c.name;
        const Before before = start(c);
        CHECK(DM::Move(c.item, hooks(c)) == Error::none);
        judge(c, before, Error::none);
    }
    two_devices = false;
    refused(file, mod, compressed);
    large(file);
    fs::remove_all(work);
    std::puts("drive move: ok");
    return 0;
}
