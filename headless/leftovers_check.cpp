// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of headless/leftovers.h (tools/check-leftovers.py): the app is killed at each step of a
// download and an install, started again, and the folder tree compared with the one expected.
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "leftovers.h"
#include "mod_install.h"

extern "C" int sceKernelGetdents(int fd, char* buffer, int size) {
    return static_cast<int>(::syscall(SYS_getdents64, fd, buffer, size));
}

using namespace Eden;
namespace MI = Eden::ModInstall;
namespace MT = Eden::ModTemp;
namespace BJ = Eden::BrowserJobs;
namespace LO = Eden::Leftovers;
namespace fs = std::filesystem;

#define CHECK(what)                                                 \
    do {                                                            \
        if (!(what)) {                                              \
            std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #what); \
            std::_Exit(1);                                          \
        }                                                           \
    } while (0)

static constexpr std::uint64_t kTitle = 0x0100ABCD0000F000ull;
using Tree = std::map<std::string, std::string>; // path -> content ("/" a folder, "->" a link)

static std::string read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void write(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
static Tree tree(const std::string& root) {
    Tree found;
    if (!fs::exists(root)) return found;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const std::string name = entry.path().string().substr(root.size() + 1);
        // (the empty folder of the jobs may stay or go)
        if (name == MT::kFolder || name.ends_with("work-places.txt")) continue;
        found[name] = entry.is_symlink() ? "->" : entry.is_directory() ? "/" : read(entry.path().string());
    }
    return found;
}
static void show(const Tree& a, const Tree& b) {
    for (const auto& [name, value] : a)
        if (!b.count(name) || b.at(name) != value) std::fprintf(stderr, "  only in the first: %s\n", name.c_str());
    for (const auto& [name, value] : b)
        if (!a.count(name) || a.at(name) != value) std::fprintf(stderr, "  only in the second: %s\n", name.c_str());
}

static LO::Setup setup(const std::string& tmp, const std::string& place) {
    return {tmp + "/work-places.txt", {place}, {{place + "/cache", ".new"}}, {place + "/gamebanana.json.new"}};
}
// The app started again: a process of its own, as Start is once a process.
static void restart(const std::string& tmp, const std::string& place) {
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        LO::Start(setup(tmp, place));
        LO::Wait();
        std::_Exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
// Runs `work` in a process that is killed by it.
template <class Work>
static void killed(Work work) {
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        work();
        std::_Exit(3); // the step was never reached
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static const char* stop_at = nullptr;
static int stop_after = 0;
static void stop(const char* step) {
    if (std::string_view{step} == stop_at && stop_after-- == 0) ::raise(SIGKILL);
}

static void install(const std::string& mods, const std::string& zip, std::uint64_t file, int unpack_kill,
                    bool before_commit) {
    const auto plan = MI::Inspect(zip, kTitle);
    CHECK(plan.error == MI::Error::none);
    const std::string job = MT::NewJob(mods);
    CHECK(!job.empty());
    write(job + "/download.zip", read(zip));
    int calls = 0;
    CHECK(MI::Unpack(zip, plan, job + "/unpacked", [&] {
              if (unpack_kill >= 0 && calls++ == unpack_kill) ::raise(SIGKILL);
              return false;
          }) == MI::Error::none);
    if (before_commit) ::raise(SIGKILL);
    MI::Source source{9, file, "", std::string(32, 'b'), ""};
    CHECK(MI::Commit(mods, kTitle, job + "/unpacked", plan, source, "Hat").error == MI::Error::none);
    MT::EndJob(job);
}

static void steps(const std::string& zips, const std::string& tmp) {
    const std::string first = zips + "/first.zip", second = zips + "/second.zip";
    const auto fresh = [&](const std::string& place) {
        fs::remove_all(place);
        const std::string mods = place + "/mods";
        fs::create_directories(mods);
        install(mods, first, 1, -1, false);
        write(mods + "/0100ABCD0000F000/Own mod/romfs/mine.txt.new", "the player's");
        write(mods + "/0100ABCD0000F000/Own mod/cheats/notes.txt", "the player's");
    };
    // What the player has before, and after the second install ran to its end.
    const std::string place = tmp + "/place";
    fresh(place);
    const Tree old = tree(place);
    install(place + "/mods", second, 2, -1, false);
    const Tree updated = tree(place);
    CHECK(old != updated);

    const auto after = [&](const char* what, const Tree& expected, auto work) {
        fresh(place);
        killed([&] { work(place + "/mods"); });
        restart(tmp, place);
        const Tree now = tree(place);
        if (now != expected) {
            std::fprintf(stderr, "after a stop while %s:\n", what);
            show(now, expected);
            std::_Exit(1);
        }
    };
    after("downloading", old, [&](const std::string& mods) {
        write(MT::NewJob(mods) + "/download.zip", "half of it");
        ::raise(SIGKILL);
    });
    for (int call = 0; call < 3; ++call)
        after("unpacking", old, [&](const std::string& mods) { install(mods, second, 2, call, false); });
    after("checking", old, [&](const std::string& mods) { install(mods, second, 2, -1, true); });
    // Every point of the renames: two releases move in (one replaces, one is new), one is gone.
    int points = 0;
    for (const auto& [step, times] : {std::pair{"noted", 2}, std::pair{"replacing", 2}, std::pair{"moved", 2},
                                      std::pair{"gone", 1}})
        for (int nth = 0; nth < times; ++nth, ++points)
            after(step, old, [&](const std::string& mods) {
                stop_at = step;
                stop_after = nth;
                MT::AtStep = stop;
                install(mods, second, 2, -1, false);
            });
    CHECK(points == 7);
    after("ending the job", updated, [&](const std::string& mods) {
        stop_at = "committed";
        stop_after = 0;
        MT::AtStep = stop;
        install(mods, second, 2, -1, false);
    });
    // A note cut short in the middle of its path moves nothing.
    after("writing the note", old, [&](const std::string& mods) {
        const std::string job = MT::NewJob(mods);
        write(job + "/unpacked/journal.txt", "-\t" + mods);
        ::raise(SIGKILL);
    });
}

static void everything_else(const std::string& tmp) {
    const std::string place = tmp + "/other", mods = place + "/mods", mod = mods + "/0100ABCD0000F000/Hat";
    fs::create_directories(mods);
    write(tmp + "/outside/file", "keep");
    write(mod + "/romfs/a", "a");
    const Tree clean = tree(place);
    write(mod + "/" + std::string{MI::kSource} + ".new", "half");
    write(mod + "/cheats/00112233445566AA.txt.new", "half");
    write(mods + ".download/x", "old test build's");
    write(place + "/cache/1.tga.new", "half");
    write(place + "/gamebanana.json.new", "half");
    const std::string job = MT::NewJob(mods);
    write(job + "/download.zip", "0123456789");
    fs::create_directory_symlink(tmp + "/outside", job + "/link");
    // Browser downloads: one that was running goes, one the player paused stays, an old one goes.
    const auto browser = [&](const char* id, bool paused) {
        CHECK(BJ::MakeRoot(place));
        BJ::Job made;
        made.id = id;
        made.name = "mod.zip";
        made.paused = paused;
        made.size = 8;
        made.done = 4;
        fs::create_directories(BJ::Folder(place, made));
        write(BJ::PartPath(place, made), "half");
        CHECK(BJ::Save(place, made));
        return made;
    };
    browser("job-0000000000000001", false);
    browser("job-0000000000000002", true);
    BJ::Job stale = browser("job-0000000000000003", true);
    std::string state = read(BJ::Folder(place, stale) + "/state.txt");
    state.replace(state.find("when="), std::string::npos, "when=1000\n");
    write(BJ::Folder(place, stale) + "/state.txt", state);

    restart(tmp, place);
    CHECK(read(tmp + "/outside/file") == "keep");
    CHECK(fs::exists(place + "/browser-downloads/job-0000000000000002/file.part"));
    CHECK(!fs::exists(place + "/browser-downloads/job-0000000000000001"));
    CHECK(!fs::exists(place + "/browser-downloads/job-0000000000000003"));
    fs::remove_all(place + "/browser-downloads");
    fs::remove_all(place + "/cache");
    fs::create_directories(mod + "/romfs");
    Tree now = tree(place);
    now.erase("mods/0100ABCD0000F000/Hat/cheats");
    if (now != clean) {
        show(now, clean);
        std::_Exit(1);
    }

    // A place used before (another folder, a USB drive) is remembered, and swept when it appears.
    const std::string usb = tmp + "/usb", app = tmp + "/app";
    fs::create_directories(app);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        LO::Start(setup(tmp, app));
        LO::Wait();
        fs::create_directories(usb + "/mods");
        const std::string live = MT::NewJob(usb + "/mods"); // writes the place down
        CHECK(!live.empty());
        write(live + "/x", "a job under way");
        LO::Look(); // the place was swept before that job: it is not touched again
        CHECK(fs::exists(live + "/x"));
        fs::rename(usb, usb + "-out"); // the drive is taken out
        LO::Look();
        fs::rename(usb + "-out", usb); // and put back, with what was left on it
        LO::Look();
        CHECK(!fs::exists(live));
        std::_Exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(read(tmp + "/work-places.txt").find(usb + "\n") != std::string::npos);
    write(usb + "/mod-downloads/job-00000000000000aa/download.zip", "left");
    restart(tmp, app); // the app's own folder now; the drive is one it remembers
    CHECK(!fs::exists(usb + "/mod-downloads"));
}

// A game file replaced by a whole new one (disk_files.h Replace), stopped at each point of it.
static void replaced(const std::string& tmp) {
    const std::string roms = tmp + "/replaced/roms", game = roms + "/a game.nup", part = game + ".slim.part", ready = game + ".ready";
    const auto start = [&] {
        const pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            LO::Start({tmp + "/replaced/places.txt", {tmp + "/replaced"}, {{roms, ".nup.slim.part"}, {roms, ".nup.ready"}}, {}});
            LO::Wait();
            std::_Exit(0);
        }
        int status = 0;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    const auto only = [&](const char* text) { return read(game) == text && !fs::exists(part) && !fs::exists(ready); };
    write(game, "old"), write(part, "new");
    CHECK(Eden::Disk::Replace(part, game) && only("new"));
    write(part, "newer"); // not said to be whole: goes
    start();
    CHECK(only("new"));
    write(ready, "newer"); // the old one is still there: that one stays
    start();
    CHECK(only("new"));
    fs::remove(game), write(ready, "newer"); // a drive pulled out between the two: the whole one gets the name
    start();
    CHECK(only("newer"));
    CHECK(!Eden::Disk::Replace(part, game) && only("newer")); // (there is none)
    fs::remove(game), fs::create_directory(game), write(part, "new"); // cannot be replaced: what is there stays
    CHECK(!Eden::Disk::Replace(part, game) && fs::is_directory(game) && !fs::exists(ready));
    CHECK(Eden::Disk::NotThere(roms + "/none") && !Eden::Disk::NotThere(game) && !Eden::Disk::SyncFolder(roms + "/none") && Eden::Disk::SyncFolder(roms));
    fs::remove_all(tmp + "/replaced");
}

int main(int, char** argv) {
    replaced(argv[1]);
    steps(argv[2], argv[1]);
    everything_else(argv[1]);
    return 0;
}
