// SPDX-License-Identifier: GPL-3.0-or-later
// What content_compat.h needs read with Eden, the same way for the launcher (metadata_bridge.cpp
// eden_list_contents) and the start of a game (main.cpp, from what Eden registered for it).
// Defined in metadata_bridge.cpp.
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "package_kind.h"

namespace FileSys {
class VfsDirectory;
class VfsFile;
}

namespace Eden::Compat {
// Opening a package puts its tickets' keys in Eden's one key store, which has no lock of its own: one thread at a time.
// (The menu's own, and those that measure a game and make one file of it; what is open is read without it.)
std::recursive_mutex& Opening();
// What kind of package a file is (package_kind.h): its extension, else its first bytes, so that a package without its
// extension ("KC8D DLC unlocker") is read too.
Package::Kind PackageKind(const std::shared_ptr<FileSys::VfsFile>& file);
// The build IDs of a program NCA's code (its ExeFS: main, subsdk*, sdk, rtld), as BuildId gives
// them: what code patches and cheats name. An update's program NCA holds all of its code. Empty
// when it cannot be read.
std::vector<std::string> ProgramBuildIds(const std::shared_ptr<FileSys::VfsFile>& program_nca);
// The same of an ExeFS, wherever it lies.
std::vector<std::string> ExeFsBuildIds(const std::shared_ptr<FileSys::VfsDirectory>& exefs);
// What a .nup file with several updates holds (nup_container.h HoldsVersions): its base game (update 0) and each
// update, with the version numbers and labels their own files had. Empty for any other file: it is played with the
// update in it, and none is listed.
struct NupContent {
    bool update = false;
    std::uint64_t title_id = 0; // the update's own (the game's | 0x800)
    std::uint32_t version = 0;
    std::string label;          // "3.0.3"; empty: it has none
    std::shared_ptr<FileSys::VfsDirectory> exefs;
};
std::vector<NupContent> NupContents(const std::shared_ptr<FileSys::VfsFile>& file);
// A meta NCA's content meta: its title version, and for a DLC the application version it needs
// (RequiredApplicationVersion). False when it cannot be read.
bool ReadMeta(const std::shared_ptr<FileSys::VfsFile>& meta_nca, std::uint32_t* version, std::uint32_t* required);
} // namespace Eden::Compat
