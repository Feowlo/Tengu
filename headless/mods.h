// SPDX-License-Identifier: GPL-3.0-or-later
// Mods: what the player put in the game files folder's mods/ (next to roms/), in the layout Eden's
// patch manager reads and mod archives come in:
//
//   mods/<title ID, 16 hex digits>/<mod name>/exefs/    code patches (*.pchtxt, *.ips) or whole
//                                                       replacement files (main, subsdk0, ...)
//                                           /romfs/     game files that replace the game's own
//                                           /romfs_ext/ (also romfslite/)
//                                           /cheats/    <build ID>.txt
//                                           /memory-size.txt  optional: 6 or 8, the console
//                                                       memory in GB the mod needs (memory_size.h)
//   mods/<title ID>/cheat_<anything>.txt                 cheats without a folder
//
// Mods also come as they are packed for a modded console or other emulators, each in a folder of
// its own right in mods/ (its name is the mod's), and are read where they are:
//
//   mods/<mod>/atmosphere/contents/<title ID>/{romfs,exefs,cheats,...}   Atmosphere's LayeredFS
//   mods/<mod>/contents/<title ID>/...                                   the same without atmosphere/
//   mods/<mod>/atmosphere/exefs_patches/<any>/<build ID>.ips (.pchtxt)   code patches by build ID
//   mods/<mod>/exefs_patches/<any>/<build ID>.ips
//   mods/<mod>/{romfs,exefs,cheats,...}                                  no title: see below
//
// (also one folder further down: mods/<pack>/<mod>/atmosphere/..., as archives are often
// unpacked). A mod with a contents/<title ID>/ folder is that game's. Its exefs_patches/ go with it,
// once: a patch for a build its exefs/ already patches (the same IPS in both places, as packs ship
// it for either loader) is not applied twice. A mod that names no game (exefs_patches/ alone, or
// romfs/ and exefs/ right in its folder) is a game's when the launcher matched its code patches or
// cheats to the build IDs of an installed game or update (content_compat.h MatchLoose), or when the
// player gave it to one (Library > Game settings > Mods, "Mods without a game"): Assigned() holds
// both (settings_store.h mod_games). Until then it is listed among the mods without a game.
// Eden's patch manager reads mods/<title ID>/ only: main.cpp hands it a view of all of a game's
// mods, whatever their layout (mods_view.h).
//
// Eden applies every mod of the running game, in the order of their names, except those the
// launcher switched off (settings_store.h keeps their names per game; main.cpp hands them to
// Eden). A mod with one cheat runs it whenever the mod is on. A mod that lists several, as cheat
// collections do, has each of them chosen on its own (patch_library.h reads their names; the
// chosen ones are kept per game too, and cheats.h switches the others off in Eden's list): none
// of them runs until it is chosen. This header only looks: the launcher lists a game's mods with it and main.cpp names
// them in the log. The title's folder is found whatever the case of its letters (the derived
// bis_factory.cpp does the same for Eden), and is never created behind the player's back.
#pragma once
#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "cheats.h"
#include "drive_folders.h"
#include "patch_library.h"
#if defined(__PROSPERO__)
#include "native_directory.h"
#endif

namespace Eden::Mods {
namespace fs = std::filesystem;

enum : unsigned {
    kCode = 1,    // exefs: patches or replacement code
    kFiles = 2,   // romfs: replacement game files
    kCheats = 4,  // cheats
};

// Where a mod was found (the comment above).
enum class Layout : std::uint8_t {
    title_folder, // mods/<title ID>/<mod>/
    cheat_file,   // mods/<title ID>/cheat_<anything>.txt
    contents,     // mods/<mod>/[atmosphere/]contents/<title ID>/
    loose,        // mods/<mod>/ naming no game: matched by build ID or given by the player
};

struct Mod {
    std::string name;  // the folder's (or cheat file's) name: what Eden's disabled list holds
    unsigned kinds = 0;
    // Its cheats when it lists several: each is chosen on its own. Empty for a single cheat.
    std::vector<Patches::Entry> cheats;
    Layout layout = Layout::title_folder;
    // The folder whose romfs/, exefs/, cheats/ ... Eden applies (the cheat file itself for a
    // cheat_file); empty for a mod of exefs_patches/ alone.
    std::string folder;
    // Code patches from exefs_patches/ that its folder's exefs/ does not already have (by build ID).
    std::vector<std::string> patches;
    bool given = false; // loose: the player gave it to the game (else its build IDs matched)
};

inline std::string Lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

inline std::string TitleName(uint64_t title_id) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016" PRIX64, title_id);
    return name;
}

inline std::vector<fs::directory_entry> ListFolder(const fs::path& folder) {
    std::error_code error;
    if (!fs::is_directory(folder, error) || error) return {};
#if defined(__PROSPERO__)
    // The console's directory iterator needs this reader (native_directory.h).
    auto entries = Eden::ReadNativeDirectory(folder, error);
    if (error) entries.clear();
    return entries;
#else
    std::vector<fs::directory_entry> entries;
    for (fs::directory_iterator it{folder, error}, end; !error && it != end; it.increment(error))
        entries.push_back(*it);
    return entries;
#endif
}

inline bool IsFolder(const fs::directory_entry& entry) {
    std::error_code error;
    return entry.is_directory(error) && !error;
}

// The game's folder in mods/ (root), or empty when it has none.
inline std::string TitleFolder(const std::string& root, uint64_t title_id) {
    if (title_id == 0) return {};
    const std::string wanted = Lower(TitleName(title_id));
    for (const auto& entry : ListFolder(root))
        if (IsFolder(entry) && Lower(entry.path().filename().string()) == wanted) return entry.path().string();
    return {};
}

// The path the launcher tells the player to use for a game's mods.
inline std::string TitleFolderToCreate(const std::string& root, uint64_t title_id) {
    return root + "/" + TitleName(title_id);
}

// What a mod's folder holds, as Eden will use it.
inline unsigned Kinds(const fs::path& mod) {
    static constexpr std::string_view kCodeFiles[] = {"main", "main.npdm", "rtld", "sdk", "subsdk0", "subsdk1",
        "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9"};
    unsigned kinds = 0;
    for (const auto& part : ListFolder(mod)) {
        if (!IsFolder(part)) continue;
        const std::string name = Lower(part.path().filename().string());
        const auto inside = ListFolder(part.path());
        if (inside.empty()) continue;
        if (name == "romfs" || name == "romfslite" || name == "romfs_ext") kinds |= kFiles;
        if (name == "cheats") kinds |= kCheats;
        if (name != "exefs") continue;
        for (const auto& file : inside) {
            const std::string file_name = file.path().filename().string();
            const std::string extension = file.path().extension().string();
            if (extension == ".ips" || extension == ".pchtxt" ||
                std::find(std::begin(kCodeFiles), std::end(kCodeFiles), file_name) != std::end(kCodeFiles))
                kinds |= kCode;
        }
    }
    return kinds;
}

// The cheats a mod lists (its cheats/ folder's files, one per build of the game, or a loose cheat
// file), once per name, when there are several. name: the mod's.
inline std::vector<Patches::Entry> CheatList(const fs::path& path, bool folder, const std::string& name) {
    std::vector<fs::path> files;
    if (!folder) {
        files.push_back(path);
    } else {
        for (const auto& part : ListFolder(path)) {
            if (!IsFolder(part) || Lower(part.path().filename().string()) != "cheats") continue;
            for (const auto& file : ListFolder(part.path()))
                if (!IsFolder(file) && Lower(file.path().extension().string()) == ".txt") files.push_back(file.path());
        }
    }
    std::sort(files.begin(), files.end());
    std::vector<Patches::Entry> cheats;
    std::set<std::string> known; // (a set: a downloaded collection lists hundreds)
    for (const auto& file : files) {
        std::ifstream in(file, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        if (text.size() > (4u << 20)) continue;  // cheat files are small; anything larger is not one
        for (auto& entry : Patches::ParseCheats(text, name)) {
            if (known.insert(Eden::Cheats::Key(name, entry.name)).second) cheats.push_back(std::move(entry));
        }
    }
    // Downloaded cheats are each chosen, also a single one (cheats.h).
    if (cheats.size() < 2 && name != Eden::Cheats::kDatabaseMod) cheats.clear();
    return cheats;
}
inline std::vector<Patches::Entry> CheatList(const fs::directory_entry& mod) {
    return CheatList(mod.path(), IsFolder(mod), mod.path().filename().string());
}

// ---- the layouts of mods packed for other loaders

// A title ID as a folder names it: 16 hex digits (either case).
inline uint64_t TitleOfName(std::string_view name) {
    if (name.size() != 16) return 0;
    uint64_t id = 0;
    for (const char c : name) {
        const int digit = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                        : std::isxdigit(static_cast<unsigned char>(c)) ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
                                                                       : -1;
        if (digit < 0) return 0;
        id = id << 4 | static_cast<uint64_t>(digit);
    }
    return id;
}

// A folder's subfolder, whatever the case of its letters; empty when there is none.
inline fs::path Child(const fs::path& folder, std::string_view wanted) {
    const std::string lower = Lower(wanted);
    for (const auto& entry : ListFolder(folder))
        if (IsFolder(entry) && Lower(entry.path().filename().string()) == lower) return entry.path();
    return {};
}

// The build ID a code patch file is for, as its name says it ("<build ID>.ips"): upper case, the
// zeros at its end left out. Empty when its name is not one (a .pchtxt names it inside).
inline std::string PatchKey(const fs::path& file) {
    std::string stem = file.filename().string();
    stem = stem.substr(0, stem.find('.'));
    if (stem.empty() || stem.size() > 64) return {};
    for (char& c : stem) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    while (stem.size() > 1 && stem.back() == '0') stem.pop_back();
    return stem;
}
inline bool IsPatchFile(const fs::path& file) {
    const std::string extension = file.extension().string();
    return extension == ".ips" || extension == ".pchtxt";
}

// The code patches of exefs_patches/<any>/ under base.
inline std::vector<fs::path> ExefsPatches(const fs::path& base) {
    std::vector<fs::path> files;
    const fs::path patches = Child(base, "exefs_patches");
    if (patches.empty()) return files;
    for (const auto& set : ListFolder(patches)) {
        if (IsFolder(set)) {
            for (const auto& file : ListFolder(set.path()))
                if (!IsFolder(file) && IsPatchFile(file.path())) files.push_back(file.path());
        } else if (IsPatchFile(set.path())) {
            files.push_back(set.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

// The patches a mod adds to its folder's exefs/: those for a build no patch there (or before them)
// is for already.
inline std::vector<std::string> NewPatches(const std::string& folder, const std::vector<fs::path>& patches) {
    std::set<std::string> seen;
    if (!folder.empty())
        if (const fs::path exefs = Child(folder, "exefs"); !exefs.empty())
            for (const auto& file : ListFolder(exefs))
                if (!IsFolder(file) && IsPatchFile(file.path())) {
                    const std::string key = PatchKey(file.path());
                    seen.insert(key.empty() ? Lower(file.path().filename().string()) : key);
                }
    std::vector<std::string> added;
    for (const fs::path& file : patches) {
        const std::string key = PatchKey(file);
        if (seen.insert(key.empty() ? Lower(file.filename().string()) : key).second) added.push_back(file.string());
    }
    return added;
}

// What a mod of another layout holds: its folder's kinds, and code when it has patches of its own.
inline Mod MakeMod(std::string name, Layout layout, std::string folder, std::vector<std::string> patches) {
    Mod mod;
    mod.name = std::move(name);
    mod.layout = layout;
    mod.folder = std::move(folder);
    mod.patches = std::move(patches);
    mod.kinds = (mod.folder.empty() ? 0u : Kinds(mod.folder)) | (mod.patches.empty() ? 0u : unsigned{kCode});
    if (mod.kinds & kCheats) mod.cheats = CheatList(mod.folder, true, mod.name);
    return mod;
}

// Whether a folder holds what a mod is made of, right in it.
inline bool HoldsModParts(const fs::path& folder) {
    for (const auto& part : ListFolder(folder)) {
        if (!IsFolder(part)) continue;
        const std::string name = Lower(part.path().filename().string());
        if (name == "atmosphere" || name == "contents" || name == "exefs_patches" || name == "romfs" ||
            name == "romfslite" || name == "romfs_ext" || name == "exefs" || name == "cheats")
            return true;
    }
    return false;
}

// Every mod in mods/: by game, and those that name none.
struct Index {
    std::map<uint64_t, std::vector<Mod>> titled;
    std::vector<Mod> loose;
};

// One mod's folder of another layout (name: the mod's): its games' mods, or one loose mod.
inline void ScanPacked(const fs::path& folder, const std::string& name, Index& index) {
    const fs::path atmosphere = Child(folder, "atmosphere");
    std::vector<fs::path> patches = ExefsPatches(folder);
    std::vector<std::pair<uint64_t, fs::path>> titles;
    for (const fs::path& base : {atmosphere, folder}) {
        if (base.empty()) continue;
        if (base == atmosphere)
            for (fs::path& patch : ExefsPatches(base)) patches.push_back(std::move(patch));
        if (const fs::path contents = Child(base, "contents"); !contents.empty())
            for (const auto& entry : ListFolder(contents))
                if (const uint64_t title = TitleOfName(entry.path().filename().string()); title && IsFolder(entry))
                    titles.emplace_back(title, entry.path());
    }
    bool added = false;
    for (const auto& [title, path] : titles) {
        Mod mod = MakeMod(name, Layout::contents, path.string(), NewPatches(path.string(), patches));
        if (mod.kinds == 0) continue;
        index.titled[title].push_back(std::move(mod));
        added = true;
    }
    if (added || !titles.empty()) return;
    // No game named: romfs/, exefs/, cheats/ right in it, and its exefs_patches/.
    const bool parts = HoldsModParts(folder) && Kinds(folder) != 0;
    Mod mod = MakeMod(name, Layout::loose, parts ? folder.string() : std::string{},
                      NewPatches(parts ? folder.string() : std::string{}, patches));
    if (mod.kinds != 0) index.loose.push_back(std::move(mod));
}

// Reads mods/ (root): each game's folder, and each mod of another layout.
inline Index ScanOne(const std::string& root) {
    Index index;
    for (const auto& entry : ListFolder(root)) {
        if (!IsFolder(entry)) continue;
        const std::string name = entry.path().filename().string();
        if (const uint64_t title = TitleOfName(name)) {
            std::vector<Mod>& mods = index.titled[title];
            for (const auto& item : ListFolder(entry.path())) {
                const std::string item_name = item.path().filename().string();
                if (IsFolder(item)) {
                    if (const unsigned kinds = Kinds(item.path())) {
                        Mod mod;
                        mod.name = item_name;
                        mod.kinds = kinds;
                        if (kinds & kCheats) mod.cheats = CheatList(item);
                        mod.folder = item.path().string();
                        mods.push_back(std::move(mod));
                    }
                } else if (item_name.starts_with("cheat_")) {
                    Mod mod;
                    mod.name = item_name;
                    mod.kinds = kCheats;
                    mod.cheats = CheatList(item);
                    mod.layout = Layout::cheat_file;
                    mod.folder = item.path().string();
                    mods.push_back(std::move(mod));
                }
            }
            continue;
        }
        if (HoldsModParts(entry.path())) {
            ScanPacked(entry.path(), name, index);
            continue;
        }
        // A pack of mods, one folder further down: each named after the pack (and its own folder
        // when there are several).
        std::vector<fs::path> inner;
        for (const auto& item : ListFolder(entry.path()))
            if (IsFolder(item) && HoldsModParts(item.path())) inner.push_back(item.path());
        std::sort(inner.begin(), inner.end());
        for (const fs::path& path : inner)
            ScanPacked(path, inner.size() == 1 ? name : name + " - " + path.filename().string(), index);
    }
    return index;
}
// With the mods folders of the USB drives (drive_folders.h). A mod that is in two of them is taken from the first.
inline Index Scan(const std::string& root) {
    Index index = ScanOne(root);
    const auto add = [](std::vector<Mod>& to, std::vector<Mod>& from) {
        const std::size_t before = to.size();
        for (Mod& mod : from)
            if (std::none_of(to.begin(), to.begin() + static_cast<std::ptrdiff_t>(before), [&](const Mod& known) { return known.name == mod.name; })) to.push_back(std::move(mod));
    };
    for (const std::string& folder : DriveFolders::All(root, "mods")) {
        if (folder == root) continue;
        Index more = ScanOne(folder);
        for (auto& [title, mods] : more.titled) add(index.titled[title], mods);
        add(index.loose, more.loose);
    }
    return index;
}

// The player's and the launcher's choice of game for the mods that name none (settings_store.h
// mod_games): mod name -> title ID, and whether the player chose it.
struct Assignment {
    uint64_t title_id = 0;
    bool by_player = false;
};
inline std::map<std::string, Assignment>& AssignedStore() {
    static std::map<std::string, Assignment> assigned;
    return assigned;
}
inline std::mutex& AssignedMutex() {
    static std::mutex mutex;
    return mutex;
}
inline std::map<std::string, Assignment> Assigned() {
    const std::lock_guard lock(AssignedMutex());
    return AssignedStore();
}
inline void SetAssigned(std::map<std::string, Assignment> assigned) {
    const std::lock_guard lock(AssignedMutex());
    AssignedStore() = std::move(assigned);
}

// The game's mods in an index, in the order Eden applies them. Two mods of one name (a game's
// folder and a pack) are told apart by a number after the second.
inline std::vector<Mod> List(const Index& index, uint64_t title_id,
                             const std::map<std::string, Assignment>& assigned) {
    std::vector<Mod> mods;
    if (title_id == 0) return mods;
    if (const auto found = index.titled.find(title_id); found != index.titled.end()) mods = found->second;
    for (const Mod& loose : index.loose)
        if (const auto at = assigned.find(loose.name); at != assigned.end() && at->second.title_id == title_id) {
            mods.push_back(loose);
            mods.back().given = at->second.by_player;
        }
    // The game's own folder's keep their names.
    const auto packed = [](const Mod& mod) { return mod.layout != Layout::title_folder && mod.layout != Layout::cheat_file; };
    std::stable_sort(mods.begin(), mods.end(), [&](const Mod& a, const Mod& b) { return !packed(a) && packed(b); });
    std::set<std::string> taken;
    for (Mod& mod : mods) {
        if (taken.insert(mod.name).second) continue;
        for (int n = 2;; ++n)
            if (std::string other = mod.name + " (" + std::to_string(n) + ")"; taken.insert(other).second) {
                for (Patches::Entry& cheat : mod.cheats)
                    if (cheat.id.starts_with(mod.name + "#")) cheat.id = other + cheat.id.substr(mod.name.size());
                mod.name = std::move(other);
                break;
            }
    }
    std::sort(mods.begin(), mods.end(), [](const Mod& a, const Mod& b) { return a.name < b.name; });
    return mods;
}

// The game's mods, read now, in the order Eden applies them.
inline std::vector<Mod> List(const std::string& root, uint64_t title_id) {
    if (title_id == 0) return {};
    return List(Scan(root), title_id, Assigned());
}

// The mods that name no game and are nobody's yet.
inline std::vector<Mod> Unassigned(const Index& index, const std::map<std::string, Assignment>& assigned) {
    std::vector<Mod> mods;
    for (const Mod& mod : index.loose)
        if (const auto at = assigned.find(mod.name); at == assigned.end() || at->second.title_id == 0) mods.push_back(mod);
    return mods;
}

// The index as read at most max_age ago (the launcher's lists and its version picker read it many
// times a second; reading mods/ is a few folders per mod, never their files' trees).
inline std::shared_ptr<const Index> Indexed(const std::string& root, std::chrono::milliseconds max_age) {
    struct Cache {
        std::mutex mutex;
        std::string root;
        std::chrono::steady_clock::time_point at;
        std::shared_ptr<const Index> index;
    };
    static Cache cache;
    const auto now = std::chrono::steady_clock::now();
    {
        const std::lock_guard lock(cache.mutex);
        if (cache.index && cache.root == root && now - cache.at <= max_age) return cache.index;
    }
    auto index = std::make_shared<const Index>(Scan(root));
    const std::lock_guard lock(cache.mutex);
    cache.root = root;
    cache.at = now;
    cache.index = index;
    return index;
}

// Switching one of a mod's cheats: the game's chosen cheats after it. One of a group (two frame
// rates) takes the other's place.
inline std::vector<std::string> ChooseCheat(const Mod& mod, std::string_view cheat, bool on,
                                            const std::vector<std::string>& chosen) {
    std::set<std::string> ids(chosen.begin(), chosen.end());
    for (std::size_t i = 0; i < mod.cheats.size(); ++i)
        if (mod.cheats[i].name == cheat && ids.contains(mod.cheats[i].id) != on) Patches::Toggle(mod.cheats, ids, i);
    return {ids.begin(), ids.end()};
}

// The cheats that stay off (cheats.h): of the mods that list several, those not chosen.
inline std::vector<std::string> CheatsOff(const std::vector<Mod>& mods, const std::vector<std::string>& chosen) {
    std::vector<std::string> off;
    for (const Mod& mod : mods)
        for (const auto& cheat : mod.cheats)
            if (std::find(chosen.begin(), chosen.end(), cheat.id) == chosen.end())
                off.push_back(Eden::Cheats::Key(mod.name, cheat.name));
    return off;
}

// One line for the log and the crash report: the mods in use, by name, with how many of its
// cheats are chosen after a mod that lists several.
inline std::string Summary(const std::vector<Mod>& mods, const std::vector<std::string>& disabled,
                           const std::vector<std::string>& chosen = {}) {
    std::string used;
    unsigned off = 0;
    for (const Mod& mod : mods) {
        if (std::find(disabled.begin(), disabled.end(), mod.name) != disabled.end()) {
            ++off;
            continue;
        }
        used += (used.empty() ? "" : ", ") + mod.name;
        if (mod.cheats.empty()) continue;
        const auto on = std::count_if(mod.cheats.begin(), mod.cheats.end(), [&](const Patches::Entry& cheat) {
            return std::find(chosen.begin(), chosen.end(), cheat.id) != chosen.end();
        });
        used += " (" + std::to_string(on) + " of " + std::to_string(mod.cheats.size()) + " cheats)";
    }
    if (used.empty()) used = "none";
    if (off != 0) used += " (" + std::to_string(off) + " switched off)";
    return used;
}

// The mods in use that bring code plugins through Skyline (an exefs/subsdkN plugin loader that
// loads romfs/skyline/plugins/*.nro: CTGP-DX, ARCropolis...), with how many plugins each: for the
// launch log, where a crash while such a game starts is looked into. The core runs Skyline (its
// code memory and process memory calls, Eden's Mods.md); the plugins patch the game's code as it runs.
inline std::string SkylineSummary(const std::vector<Mod>& mods, const std::vector<std::string>& disabled) {
    std::string found;
    for (const Mod& mod : mods) {
        if (mod.folder.empty() || std::find(disabled.begin(), disabled.end(), mod.name) != disabled.end()) continue;
        const fs::path skyline = Child(Child(fs::path(mod.folder), "romfs"), "skyline");
        const fs::path plugins = skyline.empty() ? fs::path{} : Child(skyline, "plugins");
        if (plugins.empty()) continue;
        unsigned count = 0;
        for (const auto& entry : ListFolder(plugins))
            if (!IsFolder(entry) && Lower(entry.path().extension().string()) == ".nro") ++count;
        found += (found.empty() ? "" : ", ") + mod.name + " (" + std::to_string(count) + " plugins)";
    }
    return found;
}
} // namespace Eden::Mods
