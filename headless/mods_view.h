// SPDX-License-Identifier: GPL-3.0-or-later
// A game's mods as Eden's patch manager reads them: one folder per mod, named as the launcher lists
// it, holding its romfs/, exefs/, cheats/ ... (and the game's loose cheat_*.txt files). mods.h
// finds mods in other layouts too (Atmosphere's contents/<title ID>/ and exefs_patches/, a mod
// folder without a title); the patch manager only knows <load folder>/<title ID>/<mod>/, so
// main.cpp hands it this view instead (BISFactory::SetModificationLoadOverride). Nothing is
// copied: the view's folders and files are the mods' own, read where they are. A mod's code
// patches from exefs_patches/ join its exefs/ (one per build ID: mods.h NewPatches). A mod whose files were
// compressed (mods_pack.h) comes this way too, its game files shown as they really are (packed_vfs.h).
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mods.h"
#include "packed_vfs.h"

#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace Eden::Mods {

// The view, or nullptr when every mod is in the game's own folder with plain files (Eden reads that as it is).
// root: the folder all mods are in.
inline FileSys::VirtualDir View(const std::string& root, const std::vector<Mod>& mods) {
    const bool other = std::any_of(mods.begin(), mods.end(), [&root](const Mod& mod) {
        return mod.layout != Layout::cheat_file && (mod.layout != Layout::title_folder || Packed::Marked(mod.folder) || !DriveFolders::Under(root, mod.folder));
    });
    if (!other) return nullptr;
    static FileSys::RealVfsFilesystem vfs;
    std::map<std::string, std::shared_ptr<Packed::SharedFiles>> all_shared; // of each mods folder: the app's, those on drives
    const auto shared_of = [&](const Mod& mod) {
        const std::string folder = Packed::SharedFolder(DriveFolders::ModsOf(root, mod.folder));
        auto& shared = all_shared[folder];
        if (!shared) shared = std::make_shared<Packed::SharedFiles>(folder, [](const std::string& path) { return vfs.OpenFile(path, FileSys::OpenMode::Read); });
        return shared;
    };
    std::vector<FileSys::VirtualFile> files;
    std::vector<FileSys::VirtualDir> folders;
    for (const Mod& mod : mods) {
        if (mod.layout == Layout::cheat_file) {
            if (auto file = vfs.OpenFile(mod.folder, FileSys::OpenMode::Read)) files.push_back(std::move(file));
            continue;
        }
        FileSys::VirtualDir real = mod.folder.empty() ? nullptr : vfs.OpenDirectory(mod.folder, FileSys::OpenMode::Read);
        const bool packed = Packed::Marked(mod.folder);
        if (mod.layout == Layout::title_folder && !packed) {
            if (real) folders.push_back(std::move(real));
            continue;
        }
        std::vector<FileSys::VirtualFile> own_files;
        std::vector<FileSys::VirtualDir> parts;
        FileSys::VirtualDir exefs;
        if (real) {
            own_files = real->GetFiles();
            for (auto& part : real->GetSubdirectories()) {
                const std::string name = Lower(part->GetName());
                if (name == "exefs" && !exefs) exefs = part;
                else if (packed && name.starts_with("romfs")) parts.push_back(std::make_shared<Packed::PlainFolder>(std::move(part), shared_of(mod)));
                else parts.push_back(std::move(part));
            }
        }
        if (!mod.patches.empty()) {
            // Its exefs/ with the patches it has from exefs_patches/.
            std::vector<FileSys::VirtualFile> code = exefs ? exefs->GetFiles() : std::vector<FileSys::VirtualFile>{};
            for (const std::string& patch : mod.patches)
                if (auto file = vfs.OpenFile(patch, FileSys::OpenMode::Read)) code.push_back(std::move(file));
            exefs = std::make_shared<FileSys::VectorVfsDirectory>(
                std::move(code), exefs ? exefs->GetSubdirectories() : std::vector<FileSys::VirtualDir>{}, "exefs");
        }
        if (exefs) parts.push_back(std::move(exefs));
        folders.push_back(std::make_shared<FileSys::VectorVfsDirectory>(std::move(own_files), std::move(parts), mod.name));
    }
    return std::make_shared<FileSys::VectorVfsDirectory>(std::move(files), std::move(folders), "mods");
}

} // namespace Eden::Mods
