// SPDX-License-Identifier: GPL-3.0-or-later
// What only this app can read, said where somebody sees it who copies games and mods with a file manager: a text file
// whose name says it, beside the compressed mods and in each of them, in mods-shared/, and beside the games that were
// made one file. (The folders keep their names: mods are known by them.) Gone once nothing there needs it.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "app_name.h"
#include "disk_files.h"
#include "mods.h"
#include "packed_name.h"

namespace Eden::ElsewhereNote {

inline constexpr const char* kMods = "READ ME - compressed mods only work in " EDEN_APP_NAME ".txt";
inline constexpr const char* kShared = "READ ME - compressed mods need this folder.txt";
inline constexpr const char* kGames = "READ ME - games made one file only work in " EDEN_APP_NAME ".txt";

inline constexpr std::string_view kModsText =
    "Some mods here are compressed. Only " EDEN_APP_NAME " can read them.\n"
    "\n"
    "In another emulator they do not work, and neither does a copy of the mod's folder alone: files that several\n"
    "mods have in common are in the folder mods-shared, beside the mods folder.\n"
    "\n"
    "To use a mod somewhere else, unpack it first and copy it after that:\n"
    "  in " EDEN_APP_NAME ", open the game's settings > Mods > Compress mods, choose the mod, then \"Unpack again\".\n"
    "\n"
    "The compressed mods are the folders with a file named compressed-files.txt in them.\n";
inline constexpr std::string_view kSharedText =
    "These files belong to the compressed mods in the mods folder. Do not delete them: the mods do not work without\n"
    "them. " EDEN_APP_NAME " deletes each one by itself when no mod needs it any more.\n"
    "\n"
    "If you copy a compressed mod to another console with " EDEN_APP_NAME ", copy this folder too.\n";
inline constexpr std::string_view kGamesText =
    "Some .nup files here were made by " EDEN_APP_NAME " from a game and its updates. Other emulators cannot play them.\n"
    "\n"
    "They cannot be turned back into the files they were made of. For another emulator, use your original\n"
    ".nsp or .xci files.\n"
    "\n"
    "These are the files:\n";

// There with this text, or not there. Written only when it changes.
inline void Set(const std::string& file, bool wanted, std::string_view text) {
    struct stat info {};
    const bool here = ::stat(file.c_str(), &info) == 0;
    if (!wanted) {
        if (here) (void)::unlink(file.c_str());
        return;
    }
    if (here && static_cast<std::uint64_t>(info.st_size) == text.size()) {
        std::string now(text.size(), '\0');
        const Disk::Handle in(::open(file.c_str(), O_RDONLY));
        if (in && Disk::ReadAt(in.get(), now.data(), now.size(), 0) && now == text) return;
    }
    const Disk::Handle out(::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666));
    if (out) (void)Disk::WriteAll(out.get(), text.data(), text.size());
}

// folders: every mod's own (ModsPack::Folders); mods: the folder mods/.
inline void Compressed(const std::string& mods, const std::vector<std::string>& folders) {
    std::map<std::string, bool> beside;
    const std::vector<std::string> roots = DriveFolders::All(mods, "mods");
    for (const std::string& root : roots) {
        beside[root];
        for (const auto& entry : Mods::ListFolder(root)) // (one whose last mod was removed)
            if (const std::string folder = root + "/" + entry.path().filename().string(); ::access((folder + "/" + kMods).c_str(), F_OK) == 0) beside[folder];
    }
    for (const std::string& folder : folders) {
        const bool packed = Packed::Marked(folder);
        Set(folder + "/" + kMods, packed, kModsText);
        bool& any = beside[folder.substr(0, folder.find_last_of('/'))];
        any = any || packed;
    }
    for (const auto& [folder, any] : beside) Set(folder + "/" + kMods, any, kModsText);
    for (const std::string& root : roots) {
        const std::string shared = Packed::SharedFolder(root);
        struct stat info {};
        if (::stat(shared.c_str(), &info) == 0) Set(shared + "/" + kShared, true, kSharedText);
    }
}

// files: the ones there that were made one file, by their path. folders: looked at also when there is none in them.
inline void Games(const std::vector<std::string>& files, const std::vector<std::string>& folders) {
    std::map<std::string, std::string> names;
    for (const std::string& folder : folders) names[folder];
    for (const std::string& file : files) {
        const std::size_t slash = file.find_last_of('/');
        names[file.substr(0, slash)] += "  " + file.substr(slash + 1) + "\n";
    }
    for (const auto& [folder, list] : names) Set(folder + "/" + kGames, !list.empty(), std::string(kGamesText) + list);
}

} // namespace Eden::ElsewhereNote
