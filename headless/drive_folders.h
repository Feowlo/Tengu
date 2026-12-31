// SPDX-License-Identifier: GPL-3.0-or-later
// What the player keeps on USB drives, beside what is in the game files folder: games/, updates/, mods/ and mods-shared/
// at the root of a drive the console reads itself (exFAT, FAT32). It gives a drive another number when it is plugged in again.
#pragma once
#include <sys/stat.h>

#include <string>
#include <vector>

namespace Eden::DriveFolders {

// Where the console mounts USB drives, without their number. (The checks have a folder of their own.)
inline std::string& Drives() {
    static std::string drives = "/mnt/usb";
    return drives;
}
// "/mnt/usb3" of what is on that drive; nothing: it is on none.
inline std::string RootOf(const std::string& path) {
    const std::size_t at = Drives().size();
    return path.size() > at + 2 && path.compare(0, at, Drives()) == 0 && path[at] >= '0' && path[at] <= '7' && path[at + 1] == '/' ? path.substr(0, at + 1) : std::string{};
}
// What stands behind the drive's number, with its slash.
inline std::string BehindDrive(const std::string& path) {
    const std::string root = RootOf(path);
    return root.empty() ? root : path.substr(root.size());
}
// The app's own folder first, there or not, and then the ones of that name on the drives that are plugged in.
inline std::vector<std::string> All(const std::string& own, const std::string& name) {
    std::vector<std::string> folders{own};
    for (char number = '0'; number <= '7'; ++number) {
        const std::string folder = Drives() + number + "/" + name;
        struct stat info {};
        if (folder != own && ::stat(folder.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) folders.push_back(folder);
    }
    return folders;
}
inline bool Under(const std::string& folder, const std::string& path) {
    return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/';
}
// The mods folder a mod is in; `own`: the app's.
inline std::string ModsOf(const std::string& own, const std::string& path) {
    const std::string root = Under(own, path) ? std::string{} : RootOf(path);
    return root.empty() ? own : root + "/mods";
}

} // namespace Eden::DriveFolders
