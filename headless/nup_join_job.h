// SPDX-License-Identifier: GPL-3.0-or-later
// A game's own files made one .nup file (nup_join.h): what the menu's job (eglantineps5/space_saver.h) needs of it,
// without the emulator's headers. Defined in nup_join_job.cpp, which opens the originals with the emulator's readers.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "disk_writer.h"
#include "nup_slim.h"

namespace Eden::NupJoin {

enum class Why {
    none,       // it can be made
    unreadable, // a file of the game cannot be opened
    alone,      // no update beside the base game
    more,       // its files hold add-ons, or programs besides the game's own: those would be lost
    stopped,
};
struct Original {
    std::string path;
    std::uint64_t size = 0;
    long long time = 0;
};
struct Sources {
    Why why = Why::unreadable;
    std::vector<Original> files;        // what it is made of, the base game's first
    std::vector<std::uint32_t> updates; // the newest first
    std::uint64_t apart = 0;            // the size of those files
    std::uint64_t bytes = 0;            // to be read once for the writing
    std::uint64_t most = 0;             // the file's size, uncompressed, if equal names and sizes were equal files
    bool later = false;                 // the base game's program file can be made again from it (nup_base_layout.h)
};
struct Hooks {
    std::function<bool()> stop;
    std::function<void(bool comparing, std::uint64_t done, std::uint64_t total)> progress;
    std::function<void()> on_thread; // first thing on each further thread
    unsigned threads = 6;
};

// paths: the base game's file, and files that may hold updates; those without one for it are left out. Reads tables only.
Sources Look(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::function<bool()>& stop);
// Makes `to`, which must not be there yet. The originals are only read. settled: asked when the file beside it is written
// and holds what the originals do, before it gets its name; false: it does not.
NupSlim::Error Make(const std::vector<std::string>& paths, std::uint64_t title, const std::string& keys, const std::string& to, const Hooks& hooks,
                    Disk::Writers* writers, const std::function<bool(const Sources&)>& settled);

// Of such a file, its updates (the newest first) and what each alone takes in it; none for any other file.
struct Inside {
    std::uint32_t version = 0;
    std::uint64_t frees = 0;
};
std::vector<Inside> UpdatesIn(const std::string& path);
// Takes one out for good; the last one stays.
NupSlim::Error TakeOut(const std::string& path, std::uint32_t version, const Hooks& hooks, Disk::Writers* writers);

} // namespace Eden::NupJoin
