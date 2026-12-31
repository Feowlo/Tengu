// SPDX-License-Identifier: GPL-3.0-or-later
// Games moved over from another emulator's folder (the setup guide's folder step): its roms/, updates/ and mods/ go to
// ours, each file or folder renamed as a whole, so nothing is there twice and it takes a moment whatever the size.
//
// Nothing is overwritten: what has the same name here stays where it is. Nor is anything copied: what lies on another
// drive cannot be renamed and stays, counted. That emulator does not find the games any more; the guide says so.
#pragma once
#include <cerrno>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <vector>

#include <filesystem>

#include "disk_files.h"

namespace Eden::GameMove {
namespace fs = std::filesystem;
inline constexpr const char* kFolders[] = {"roms", "updates", "mods-shared", "mods"};

struct Result {
    int moved = 0;       // files and folders, all three together
    int games = 0;       // of them from roms/
    int same_name = 0;   // left: something of that name is here
    int other_drive = 0; // left: on another drive
    int failed = 0;
};

inline Result Move(const fs::path& from, const fs::path& to) {
    Result result;
    std::error_code error;
    if (fs::equivalent(from, to, error)) return result;
    for (const char* folder : kFolders) {
        std::vector<fs::path> entries; // read first: the folder changes as they go
        error.clear();
        for (fs::directory_iterator at{from / folder, error}, end; !error && at != end; at.increment(error)) entries.push_back(at->path());
        if (entries.empty()) continue;
        error.clear();
        fs::create_directories(to / folder, error);
        for (const fs::path& entry : entries) {
            const fs::path target = to / folder / entry.filename();
            // (What mods have in common, packed_name.h, before they go: not the player's to count, and of one name the same.)
            if (folder == kFolders[2]) {
                if (Disk::NotThere(target)) (void)std::rename(entry.c_str(), target.c_str());
                continue;
            }
            // (Not lstat: on the console it finds nothing, and the file here was written over.)
            struct stat info {};
            if (stat(target.c_str(), &info) == 0) {
                ++result.same_name;
            } else if (errno != ENOENT) {
                ++result.failed;
            } else if (std::rename(entry.c_str(), target.c_str()) == 0) {
                ++result.moved;
                if (folder == kFolders[0]) ++result.games;
            } else if (errno == EXDEV) {
                ++result.other_drive;
            } else {
                ++result.failed;
            }
        }
    }
    return result;
}
} // namespace Eden::GameMove
