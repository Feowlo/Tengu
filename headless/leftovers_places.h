// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "assets_dir.h"
#include "drive_folders.h"
#include "drive_move.h"
#include "leftovers.h"
#include "storage_paths.h"

namespace Eden {
// What a stopped run left (closed, crashed, killed, switched off) goes, once a start of the app and before its first
// job: called as the launcher opens and as a game starts without it (leftovers.h). It ran only as a game started: a merge
// closed in the middle left its file, gigabytes, for as long as no game was played.
inline void SweepLeftovers() {
    if (!FilesystemAccess()) return;
    // The games of the USB drives (eden_services.cpp UsbGames: one folder down too). Not here: a drive may be asleep.
    const auto drives = [] {
        std::vector<std::string> games;
        for (char drive = '0'; drive <= '7'; ++drive) {
            const std::string root = std::string{"/mnt/usb"} + drive + "/games";
            if (!DirectoryExists(root)) continue;
            games.push_back(root);
            std::error_code error;
            for (const auto& entry : ReadNativeDirectory(root, error))
                if (const std::string path = root + "/" + entry.path().filename().string(); games.size() < 512 && DirectoryExists(path)) games.push_back(path);
        }
        // (What a stopped move left: drive_move.h. Before the rest: it knows what to do with a whole file, too.)
        std::vector<std::string> moved = DriveFolders::All(AssetsPath("updates"), "updates");
        moved.push_back(AssetsPath("roms"));
        moved.insert(moved.end(), games.begin(), games.end());
        for (const std::string& folder : moved) (void)DriveMove::Sweep(folder);
        for (const std::string& mods : DriveFolders::All(AssetsPath("mods"), "mods")) {
            (void)DriveMove::Sweep(Packed::SharedFolder(mods));
            std::error_code none;
            for (const auto& entry : ReadNativeDirectory(mods, none)) (void)DriveMove::Sweep(mods + "/" + entry.path().filename().string()); // (a file of cheats)
        }
        std::vector<std::pair<std::string, std::string>> half_written;
        for (const std::string& folder : games)
            for (const char* ending : {".nup.slim.part", ".nup.join.part", ".nup.ready"}) half_written.emplace_back(folder, ending);
        return half_written;
    };
    Leftovers::Start({ConfigFile("work-places.txt"),
                      {AssetsDir(), DataDir()},
                      {{ConfigFile("mods-browser"), ".new"}, {CoversDir(), ".tga.new"},
                       {AssetsPath("roms"), ".nup.slim.part"}, {AssetsPath("roms"), ".nup.join.part"}, {AssetsPath("roms"), ".nup.ready"}},
                      {ConfigFile("gamebanana.json") + ".new"},
                      drives});
}
} // namespace Eden
