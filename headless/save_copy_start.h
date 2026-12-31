// SPDX-License-Identifier: GPL-3.0-or-later
// Another emulator's saves, keys and firmware, when the setup guide was told to copy them (save_copy.h, files_copy.h): at
// the app's start, before anybody's profile is settled and before the emulator opens a save or reads the keys.
#pragma once
#include <string>

#include "assets_dir.h"
#include "diagnostics.h"
#include "files_copy.h"
#include "save_copy.h"

namespace Eden::SaveCopy {
inline void AtStart() {
    if (!FilesystemAccess()) return;
    FilesCopy::Result files;
    if (std::string folder; FilesCopy::Run(ConfigFile("copy-files-from.txt"), AssetsDir(), &files, &folder))
        Report("game files", ("from " + folder + ": keys " + (files.copied.keys ? "copied" : "not copied") + ", firmware " +
                              (files.copied.firmware ? "copied" : "not copied") + (files.error.empty() ? "" : "; " + files.error)).c_str());
    Result copied;
    std::string from;
    if (!Run(ConfigFile("copy-saves-from.txt"), UserDir(), SettingsFile(), &copied, &from)) return;
    Report("saves", (copied.error.empty() ? "copied from " + from + ": " + std::to_string(copied.games) + " games"
                                          : "not copied from " + from + ": " + copied.error).c_str());
}
} // namespace Eden::SaveCopy
