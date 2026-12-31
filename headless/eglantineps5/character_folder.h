// SPDX-License-Identifier: GPL-3.0-or-later
// The characters' pictures, as they come with the app (art/characters).
#pragma once
#include <filesystem>
#include <string>
#include <system_error>

#include "../settings_store.h"
#include "../storage_paths.h"

inline std::string CharacterFolder() { return Eden::AppFile("characters"); }
// Heaps of trophies that were laid (pe/gfx/carry_store.hpp); nowhere without access to the disk.
inline std::string HeapsFolder() { return Eden::FilesystemAccess() ? Eden::UserDir() + "/cache/heaps" : std::string{}; }

// (An id is a folder's name and nothing else: settings_store.h ValidLauncherId.)
inline std::string CharacterFile(const std::string& character, const std::string& name) {
    if (character.empty() || !Eden::ValidLauncherId(character)) return {};
    const std::string file = CharacterFolder() + "/" + character + "/" + name;
    std::error_code error;
    return std::filesystem::is_regular_file(file, error) ? file : std::string{};
}
