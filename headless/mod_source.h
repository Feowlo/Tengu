// SPDX-License-Identifier: GPL-3.0-or-later
// What a mod installed from GameBanana keeps about itself (a file in its folder), and which of
// several releases of one mod runs with a game version. Read by the launcher and at a game's start.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "content_compat.h"
#include "gamebanana.h"
#include "mods.h"

namespace Eden::ModInstall {
inline constexpr const char* kSource = "gamebanana.txt";

struct Source {
    std::uint64_t mod = 0, file = 0;
    std::string version, md5, variant;
    std::string game{};                 // the game versions the file said it is for
    std::vector<std::uint32_t> updates{}; // the installed updates it fits (0: the game without one)
    std::uint64_t added = 0;            // the file's date on the site
};
inline bool ReadSource(const std::string& folder, Source* source) {
    std::ifstream in(folder + "/" + kSource, std::ios::binary);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = line.substr(0, equals), value = line.substr(equals + 1);
        if (key == "mod") source->mod = std::strtoull(value.c_str(), nullptr, 10);
        else if (key == "file") source->file = std::strtoull(value.c_str(), nullptr, 10);
        else if (key == "version") source->version = value;
        else if (key == "md5") source->md5 = value;
        else if (key == "variant") source->variant = value;
        else if (key == "game") source->game = value;
        else if (key == "added") source->added = std::strtoull(value.c_str(), nullptr, 10);
        else if (key == "update" && source->updates.size() < 64)
            source->updates.push_back(static_cast<std::uint32_t>(std::strtoul(value.c_str(), nullptr, 10)));
    }
    return source->mod != 0;
}
inline bool WriteSource(const std::string& folder, const Source& source) {
    const auto line = [](std::string value) {
        std::replace(value.begin(), value.end(), '\n', ' ');
        return value;
    };
    // Written beside and renamed over: never a half file.
    const std::string target = folder + "/" + kSource, staged = target + ".new";
    std::string text = "mod=" + std::to_string(source.mod) + "\nfile=" + std::to_string(source.file) +
                       "\nversion=" + line(source.version) + "\nmd5=" + line(source.md5) +
                       "\nvariant=" + line(source.variant) + "\ngame=" + line(source.game) +
                       "\nadded=" + std::to_string(source.added) + "\n";
    for (const std::uint32_t update : source.updates) text += "update=" + std::to_string(update) + "\n";
    std::FILE* out = std::fopen(staged.c_str(), "wb");
    if (!out) return false;
    const bool wrote = std::fwrite(text.data(), 1, text.size(), out) == text.size();
    const bool ok = std::fclose(out) == 0 && wrote && std::rename(staged.c_str(), target.c_str()) == 0;
    if (!ok) (void)std::remove(staged.c_str());
    return ok;
}

// The folders of a game installed from mod `mod` (from any for 0): name -> source.
inline std::map<std::string, Source> InstalledIn(const std::string& root, std::uint64_t title_id, std::uint64_t mod = 0) {
    std::map<std::string, Source> found;
    const std::string title = Mods::TitleFolder(root, title_id);
    if (title.empty()) return found;
    for (const auto& entry : Mods::ListFolder(title)) {
        Source source;
        if (Mods::IsFolder(entry) && ReadSource(entry.path().string(), &source) && (mod == 0 || source.mod == mod))
            found[entry.path().filename().string()] = source;
    }
    return found;
}
// With those on USB drives.
inline std::map<std::string, Source> Installed(const std::string& root, std::uint64_t title_id, std::uint64_t mod = 0) {
    std::map<std::string, Source> found;
    for (const std::string& folder : DriveFolders::All(root, "mods")) found.merge(InstalledIn(folder, title_id, mod));
    return found;
}

// A release installed before a game update came: looked at again, by the build IDs its patches and
// cheats name (without any, by the versions its file says), and recorded when it fits.
inline void RefitIn(const std::string& root, std::uint64_t title_id, const std::vector<Compat::Build>& builds) {
    const std::string title = Mods::TitleFolder(root, title_id);
    for (auto& [name, source] : InstalledIn(root, title_id)) {
        const auto unknown = [&](const Compat::Build& build) {
            return std::find(source.updates.begin(), source.updates.end(), build.update) == source.updates.end();
        };
        if (std::none_of(builds.begin(), builds.end(), unknown)) continue;
        Mods::Mod folder;
        folder.name = name;
        folder.folder = title + "/" + name;
        folder.layout = Mods::Layout::title_folder;
        const Compat::ModFacts facts = Compat::ReadMod(folder);
        const bool named = !facts.ids.empty() || !facts.cheat_ids.empty();
        bool changed = false;
        for (const Compat::Build& build : builds) {
            if (!unknown(build)) continue;
            bool fits = false;
            if (!named) fits = Gamebanana::HintCovers(source.game, build.label);
            for (const std::string& id : facts.ids) fits |= Compat::KeyMatches(build, id, false);
            for (const std::string& id : facts.cheat_ids) fits |= Compat::KeyMatches(build, id, true);
            if (fits) {
                source.updates.push_back(build.update);
                changed = true;
            }
        }
        if (changed) (void)WriteSource(folder.folder, source);
    }
}
inline void Refit(const std::string& root, std::uint64_t title_id, const std::vector<Compat::Build>& builds) {
    for (const std::string& folder : DriveFolders::All(root, "mods")) RefitIn(folder, title_id, builds);
}

// Two releases of one mod never run together: of those switched on, the one for the update that
// starts (else one that claims no version, else the newest file) runs; the others are returned.
inline std::set<std::string> OtherReleases(const std::map<std::string, Source>& installed,
                                           const std::vector<std::string>& off, std::uint32_t update) {
    std::map<std::pair<std::uint64_t, std::string>, std::vector<const std::pair<const std::string, Source>*>> groups;
    for (const auto& entry : installed)
        if (std::find(off.begin(), off.end(), entry.first) == off.end())
            groups[{entry.second.mod, entry.second.variant}].push_back(&entry);
    std::set<std::string> others;
    for (const auto& [key, group] : groups) {
        const auto rank = [update](const Source& source) {
            const bool fits = std::find(source.updates.begin(), source.updates.end(), update) != source.updates.end();
            return std::pair{fits ? 2 : source.updates.empty() && source.game.empty() ? 1 : 0, source.file};
        };
        const auto* best = group.front();
        for (const auto* entry : group)
            if (rank(entry->second) > rank(best->second)) best = entry;
        for (const auto* entry : group)
            if (entry != best) others.insert(entry->first);
    }
    return others;
}
} // namespace Eden::ModInstall
