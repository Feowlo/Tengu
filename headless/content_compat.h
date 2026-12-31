// SPDX-License-Identifier: GPL-3.0-or-later
// Which of a game's mods and DLC go with which of its updates. One set of rules for every place
// that lets a game start with them, so none allows what another refuses: the versions editor and
// picker (pe/ui/versions.cpp), the versions made from the installed updates (game_versions.h),
// One version per mod, the game's Mods screen (pe/ui/library.cpp), the PS5 home screen tiles and,
// last, the start of the game itself (main.cpp), which checks again with what Eden registered.
//
// What a mod works with:
//   - Code patches (exefs/*.ips, IPS32 too, and *.pchtxt) and cheats (cheats/<build ID>.txt) name the
//     build of the game's code they are for, as Eden's patch manager matches them: an IPS file by
//     its name, a pchtxt by its "@nsobid-" line (both the whole build ID, zeros after it left
//     out), a cheat file by the build ID's first 16 hex digits. Each installed update (and the
//     game without one) has the build IDs of its code (main, subsdk*, sdk, rtld; read with
//     Eden, content_facts.h): a mod works with the ones whose code it names. A build ID that every
//     installed update shares (the SDK's, often) says nothing about the version and counts only
//     when it is all the mod names.
//   - Mods packed for other loaders (mods.h: Atmosphere's contents/<title ID>/ and exefs_patches/)
//     are read the same way, their exefs_patches/ IPS files included. One that names no game is
//     given the game whose builds its patches name (MatchLoose).
//   - Mods of game files only (romfs/) or whole replacement code name no build: they work with
//     what the player says ("Works with" in the game's Mods screen, settings_store.h
//     mods_works_with: "any", or update numbers, 0 for no update), else with what the mod's folder
//     says in a works-with.txt of its own (below), else nobody knows: "Version not set".
//
//   works-with.txt, beside the mod's romfs/ and exefs/ folders (a convention of this emulator; no
//   other emulator's was found): one game version per line, as the game shows it ("3.0.3", "v3.0.3"),
//   "base" for the game without an update, or "any". Lines starting with '#' are notes.
//
// What a DLC works with: the application version it requires (RequiredApplicationVersion in its
// meta data): that update or a newer one, or no update when the game itself is that new.
//
// How a start uses them (Resolve):
//   - A version that lists its own mods uses exactly those. One that does not fit its update keeps
//     the version from starting (the reason is shown, and main.cpp refuses too); one whose version
//     is not set is used (the player chose it) and marked.
//   - Otherwise the game's Mods settings: its mods that are on, minus those that do not fit the
//     update it starts with. When the game has versions, mods whose version is not set stay out
//     too: the versions made from the updates never take a mod nobody said fits them.
//   - Every installed DLC the version does not leave out, minus those its update is too old for.
// Nothing here needs the emulator.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mods.h"

namespace Eden::Compat {
namespace fs = std::filesystem;

inline constexpr const char* kWorksWithFile = "works-with.txt";

// A build ID as Eden's patch manager compares them: upper-case hex digits, 64 of them (zeros
// added at the end). Empty when the text is not one.
inline std::string BuildId(std::string_view text) {
    std::string id;
    for (const char c : text) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
        id.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (id.empty() || id.size() > 64) return {};
    id.resize(64, '0');
    return id;
}

// An update's version number as the game shows it: "3.0.3" (game_versions.h Label does the same).
inline std::string VersionLabel(std::uint32_t version) {
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u", (version >> 26) & 0x3F, (version >> 20) & 0x3F, (version >> 16) & 0xF);
    return text;
}

// One build of the game's code: an installed update, or the game without one (update 0).
struct Build {
    std::uint32_t update = 0;  // 0: no update
    std::uint32_t version = 0; // the application version it runs as (the update's; the game's own for 0)
    std::string label;         // "3.0.3"
    std::vector<std::string> ids; // its code's build IDs (BuildId); empty: not known
    // A collection of several programs (one per game in it): which program each ID is of. ids holds
    // all of them: a patch or cheat for any one of the games fits.
    std::map<std::string, int> programs{};
};

// Adds a program's build IDs to a build; a program already there keeps the ones read first.
inline void AddProgram(Build& build, int program, const std::vector<std::string>& ids) {
    for (const auto& [id, has] : build.programs)
        if (has == program) return;
    for (const std::string& id : ids) {
        build.programs[id] = program;
        if (std::find(build.ids.begin(), build.ids.end(), id) == build.ids.end()) build.ids.push_back(id);
    }
}
inline bool Collection(const Build& build) {
    return std::any_of(build.programs.begin(), build.programs.end(), [](const auto& entry) { return entry.second != 0; });
}
// The games in the collections whose programs' order is known; empty: none for this one.
inline std::string PartName(std::uint64_t title_id, int program) {
    static constexpr const char* k3DAllStars[] = {"Super Mario 64", "Super Mario Sunshine", "Super Mario Galaxy"};
    if (title_id == 0x010049900F546000ull && program >= 1 && program <= 3) return k3DAllStars[program - 1];
    return {};
}
// The programs of a collection whose build a patch ID or cheat ID (16 digits) is of. Empty for a
// game of one program.
inline std::set<int> PartsFitting(const Build& build, const std::vector<std::string>& patch_ids,
                                  const std::vector<std::string>& cheat_ids) {
    std::set<int> parts;
    if (!Collection(build)) return parts;
    for (const auto& [id, program] : build.programs)
        if (std::find(patch_ids.begin(), patch_ids.end(), id) != patch_ids.end() ||
            std::find(cheat_ids.begin(), cheat_ids.end(), id.substr(0, 16)) != cheat_ids.end())
            parts.insert(program);
    return parts;
}

struct Dlc {
    std::uint64_t title_id = 0;
    std::uint32_t required = 0; // the application version it needs
};

// What the player (or the mod's works-with.txt) says a mod works with.
struct WorksWith {
    bool any = false;
    std::vector<std::uint32_t> updates; // 0: no update
    std::vector<std::string> labels;    // from works-with.txt: "3.0.3", or "base"
    bool Set() const { return any || !updates.empty() || !labels.empty(); }
};

// As settings_store.h keeps it: "any", or update numbers in decimal.
inline WorksWith ParseWorksWith(const std::vector<std::string>& tokens) {
    WorksWith works;
    for (const std::string& token : tokens) {
        if (token == "any") {
            works.any = true;
        } else if (!token.empty() && token.size() <= 10 &&
                   std::all_of(token.begin(), token.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            const auto number = static_cast<std::uint32_t>(std::stoull(token));
            if (std::find(works.updates.begin(), works.updates.end(), number) == works.updates.end())
                works.updates.push_back(number);
        }
    }
    return works;
}
inline std::vector<std::string> WorksWithTokens(const WorksWith& works) {
    if (works.any) return {"any"};
    std::vector<std::string> tokens;
    for (const std::uint32_t update : works.updates) tokens.push_back(std::to_string(update));
    return tokens;
}

inline std::string Normalize(std::string_view label) {
    std::string text = Mods::Lower(label);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.erase(text.begin());
    if (text.size() > 1 && text[0] == 'v' && std::isdigit(static_cast<unsigned char>(text[1]))) text.erase(0, 1);
    return text;
}

// A mod's works-with.txt.
inline WorksWith ParseWorksWithFile(std::string_view text) {
    WorksWith works;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        const std::string line = Normalize(text.substr(start, end - start));
        start = end + 1;
        if (line.empty() || line[0] == '#') continue;
        if (line == "any") works.any = true;
        else if (line == "base" || line == "none") works.updates.push_back(0);
        else if (line.size() <= 32) works.labels.push_back(line);
    }
    return works;
}

// What a mod's folder says about the builds it is for.
struct ModFacts {
    std::string name;
    std::vector<std::string> ids;       // code patches: whole build IDs
    std::vector<std::string> cheat_ids; // cheat files: the first 16 hex digits
    // Whole replacement code (exefs/main, subsdk1, ...): the build IDs in their NSO headers. They
    // say which update the mod is for only when one matches an installed build (an edited main
    // keeps the build ID it had); a code of its own (a plugin loader) names nothing.
    std::vector<std::string> code_ids;
    WorksWith stated;                   // the player's, else the folder's works-with.txt
    bool Keyed() const { return !ids.empty() || !cheat_ids.empty(); }
};

// The build ID a pchtxt names ("@nsobid-<hex>"); empty when none.
inline std::string PchtxtBuildId(std::string_view text) {
    const std::size_t at = text.find("@nsobid-");
    if (at == std::string_view::npos) return {};
    std::size_t end = at + 8;
    while (end < text.size() && std::isxdigit(static_cast<unsigned char>(text[end]))) ++end;
    return BuildId(text.substr(at + 8, end - at - 8));
}

inline std::string ReadSmallFile(const fs::path& path, std::size_t limit = 1u << 20) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::string text;
    text.resize(limit);
    in.read(text.data(), static_cast<std::streamsize>(limit));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}

// The build ID in an NSO's header ("NSO0", the module ID at 0x40), for a replacement code file.
inline std::string NsoBuildId(const fs::path& file) {
    if (file.has_extension() || file.filename() == "main.npdm") return {};
    const std::string head = ReadSmallFile(file, 0x60);
    if (head.size() < 0x60 || head.compare(0, 4, "NSO0") != 0) return {};
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string id;
    for (std::size_t i = 0x40; i < 0x60; ++i) {
        const auto byte = static_cast<unsigned char>(head[i]);
        id.push_back(kHex[byte >> 4]);
        id.push_back(kHex[byte & 0xF]);
    }
    return BuildId(id);
}

// The build ID a code patch file names: an IPS by its name, a pchtxt inside. Empty for neither.
inline std::string PatchBuildId(const fs::path& file) {
    const std::string file_name = file.filename().string();
    // As the patch manager tells them apart (its extensions, as they are written).
    const std::string extension = file.extension().string();
    if (extension == ".ips") return BuildId(file_name.substr(0, file_name.find('.')));
    if (extension == ".pchtxt") return PchtxtBuildId(ReadSmallFile(file));
    return {};
}

// A mod (mods.h, any layout): its folder, and the code patches it has from exefs_patches/. A
// loose cheat file names no build.
inline ModFacts ReadMod(const Mods::Mod& source, const WorksWith& player = {}) {
    ModFacts mod;
    mod.name = source.name;
    mod.stated = player;
    for (const std::string& patch : source.patches)
        if (std::string id = PatchBuildId(patch); !id.empty() && std::find(mod.ids.begin(), mod.ids.end(), id) == mod.ids.end())
            mod.ids.push_back(std::move(id));
    if (source.layout == Mods::Layout::cheat_file || source.folder.empty()) return mod;
    WorksWith folder;
    for (const auto& part : Mods::ListFolder(source.folder)) {
        const std::string name = Mods::Lower(part.path().filename().string());
        if (!Mods::IsFolder(part)) {
            if (name == kWorksWithFile) folder = ParseWorksWithFile(ReadSmallFile(part.path(), 64u << 10));
            continue;
        }
        if (name == "exefs") {
            for (const auto& file : Mods::ListFolder(part.path())) {
                if (Mods::IsFolder(file)) continue;
                const std::string id = PatchBuildId(file.path());
                if (!id.empty() && std::find(mod.ids.begin(), mod.ids.end(), id) == mod.ids.end()) mod.ids.push_back(id);
                if (std::string code = NsoBuildId(file.path());
                    !code.empty() && std::find(mod.code_ids.begin(), mod.code_ids.end(), code) == mod.code_ids.end())
                    mod.code_ids.push_back(std::move(code));
            }
        } else if (name == "cheats") {
            for (const auto& file : Mods::ListFolder(part.path())) {
                if (Mods::IsFolder(file) || Mods::Lower(file.path().extension().string()) != ".txt") continue;
                const std::string stem = file.path().stem().string();
                if (stem.size() < 16) continue;
                std::string id = BuildId(stem.substr(0, 16));
                if (id.empty()) continue;
                id.resize(16);
                if (std::find(mod.cheat_ids.begin(), mod.cheat_ids.end(), id) == mod.cheat_ids.end())
                    mod.cheat_ids.push_back(id);
            }
        }
    }
    if (!mod.stated.Set()) mod.stated = folder;
    return mod;
}
// A mod's folder in a game's folder (mods.h layout), or a loose cheat file.
inline ModFacts ReadMod(const fs::directory_entry& entry, const WorksWith& player = {}) {
    Mods::Mod source;
    source.name = entry.path().filename().string();
    source.folder = entry.path().string();
    source.layout = Mods::IsFolder(entry) ? Mods::Layout::title_folder : Mods::Layout::cheat_file;
    return ReadMod(source, player);
}

// The game's mods (as mods.h lists them, by name), with what each works with. stated: the
// player's Works with, by mod name (settings_store.h LoadModWorksWith).
inline std::vector<ModFacts> ReadMods(const std::vector<Mods::Mod>& listed,
                                      const std::map<std::string, std::vector<std::string>>& stated = {}) {
    std::vector<ModFacts> mods;
    for (const Mods::Mod& entry : listed) {
        const auto said = stated.find(entry.name);
        mods.push_back(ReadMod(entry, said == stated.end() ? WorksWith{} : ParseWorksWith(said->second)));
    }
    std::sort(mods.begin(), mods.end(), [](const ModFacts& a, const ModFacts& b) { return a.name < b.name; });
    return mods;
}
inline std::vector<ModFacts> ReadMods(const std::string& root, std::uint64_t title_id,
                                      const std::map<std::string, std::vector<std::string>>& stated = {}) {
    return ReadMods(Mods::List(root, title_id), stated);
}

// Everything the rules look at for one game.
struct Facts {
    std::vector<Build> builds; // the installed updates and the game without one
    std::vector<Dlc> dlc;
    std::vector<ModFacts> mods;

    const Build* FindBuild(std::uint32_t update) const {
        for (const Build& build : builds)
            if (build.update == update) return &build;
        return nullptr;
    }
    const ModFacts* FindMod(std::string_view name) const {
        for (const ModFacts& mod : mods)
            if (mod.name == name) return &mod;
        return nullptr;
    }
    const Dlc* FindDlc(std::uint64_t title_id) const {
        for (const Dlc& dlc : dlc)
            if (dlc.title_id == title_id) return &dlc;
        return nullptr;
    }
    // The application version a start with this update runs as.
    std::uint32_t RunsAs(std::uint32_t update) const {
        if (update != 0) return update;
        const Build* base = FindBuild(0);
        return base ? base->version : 0;
    }
};

enum class Fit : std::uint8_t {
    yes,
    no,
    unknown, // nobody knows: its version is not set (or the update's code could not be read)
};

struct ModFit {
    Fit fit = Fit::unknown;
    bool detected = false;            // its patches or cheats name the builds (else: what was said)
    std::vector<std::uint32_t> fits;  // the installed updates it works with (0: no update), newest first
};

inline bool KeyMatches(const Build& build, const std::string& key, bool cheat) {
    for (const std::string& id : build.ids)
        if (cheat ? id.compare(0, 16, key) == 0 : id == key) return true;
    return false;
}

inline bool StatedFits(const Facts& facts, const WorksWith& stated, std::uint32_t update) {
    if (stated.any) return true;
    if (std::find(stated.updates.begin(), stated.updates.end(), update) != stated.updates.end()) return true;
    if (update == 0) return std::find(stated.labels.begin(), stated.labels.end(), "base") != stated.labels.end();
    const Build* build = facts.FindBuild(update);
    const std::string label = Normalize(build && !build->label.empty() ? build->label : VersionLabel(update));
    return std::find(stated.labels.begin(), stated.labels.end(), label) != stated.labels.end();
}

// Whether a mod works with a build of the game.
inline ModFit FitOf(const Facts& facts, const ModFacts& mod, std::uint32_t update) {
    ModFit result;
    std::vector<const Build*> known;
    for (const Build& build : facts.builds)
        if (!build.ids.empty()) known.push_back(&build);
    // Replacement code whose build ID is an installed build's says it is for that build.
    if (!mod.Keyed() && !mod.code_ids.empty()) {
        ModFacts keyed = mod;
        for (const std::string& id : mod.code_ids)
            if (std::any_of(known.begin(), known.end(), [&](const Build* build) { return KeyMatches(*build, id, false); }))
                keyed.ids.push_back(id);
        if (keyed.Keyed()) return FitOf(facts, keyed, update);
    }
    if (mod.Keyed() && !known.empty()) {
        result.detected = true;
        std::set<std::uint32_t> telling, any;
        const auto look = [&](const std::string& key, bool cheat) {
            std::set<std::uint32_t> matched;
            for (const Build* build : known)
                if (KeyMatches(*build, key, cheat)) matched.insert(build->update);
            any.insert(matched.begin(), matched.end());
            // A build ID every installed update shares tells nothing about the version.
            if (known.size() == 1 || matched.size() < known.size()) telling.insert(matched.begin(), matched.end());
        };
        for (const std::string& key : mod.ids) look(key, false);
        for (const std::string& key : mod.cheat_ids) look(key, true);
        const std::set<std::uint32_t>& fits = telling.empty() ? any : telling;
        result.fits.assign(fits.rbegin(), fits.rend());
        const Build* build = facts.FindBuild(update);
        if (!build || build->ids.empty())
            result.fit = Fit::unknown;
        else
            result.fit = fits.contains(update) ? Fit::yes : Fit::no;
        return result;
    }
    if (mod.stated.Set()) {
        for (const Build& build : facts.builds)
            if (StatedFits(facts, mod.stated, build.update)) result.fits.push_back(build.update);
        std::sort(result.fits.rbegin(), result.fits.rend());
        result.fit = StatedFits(facts, mod.stated, update) ? Fit::yes : Fit::no;
        return result;
    }
    result.fit = Fit::unknown;
    return result;
}

// The game each mod that names none (mods.h Layout::loose) is for: the one installed game whose
// code (the game's own or an update's) its code patches or cheats name. A build ID several games
// have (an SDK's) tells nothing; a mod whose builds are nobody's, or several games', stays without
// a game until the player gives it one. games: each game's builds (base title ID -> Facts::builds).
inline std::map<std::string, std::uint64_t> MatchLoose(const std::vector<Mods::Mod>& loose,
                                                      const std::map<std::uint64_t, std::vector<Build>>& games) {
    std::map<std::string, std::uint64_t> matched;
    for (const Mods::Mod& source : loose) {
        const ModFacts mod = ReadMod(source);
        if (!mod.Keyed() && mod.code_ids.empty()) continue;
        std::set<std::uint64_t> found;
        const auto look = [&](const std::string& key, bool cheat) {
            std::set<std::uint64_t> games_of_key;
            for (const auto& [title_id, builds] : games)
                for (const Build& build : builds)
                    if (KeyMatches(build, key, cheat)) games_of_key.insert(title_id);
            if (games_of_key.size() == 1) found.insert(*games_of_key.begin());
        };
        for (const std::string& key : mod.ids) look(key, false);
        for (const std::string& key : mod.cheat_ids) look(key, true);
        for (const std::string& key : mod.code_ids) look(key, false);
        if (found.size() == 1) matched[source.name] = *found.begin();
    }
    return matched;
}

// Whether a DLC works with a build of the game: it needs that application version or a newer one.
inline bool DlcFits(const Facts& facts, const Dlc& dlc, std::uint32_t update) {
    return dlc.required <= facts.RunsAs(update);
}

// The way a game starts: its update, and the mods and DLC it would use.
struct Choice {
    std::uint32_t update = 0;            // 0: no update
    bool own_mods = false;               // a version's own list of mods (else the game's Mods settings)
    std::vector<std::string> mods;       // own_mods: exactly these
    std::vector<std::string> game_mods;  // otherwise: the game's mods that are on
    bool versions = false;               // the game has versions
    std::vector<std::uint64_t> dlc_off;  // DLC the version leaves out
};

enum class Why : std::uint8_t {
    other_update,     // a mod made for (or said to work with) other updates
    version_not_set,  // a mod of the game's Mods settings whose version nobody set, in a game with versions
    needs_newer,      // a DLC that needs a newer update
};

struct Item {
    std::string mod;          // a mod's name, or
    std::uint64_t dlc = 0;    // a DLC's title ID
    Why why = Why::other_update;
    bool detected = false;            // a mod: from its patches or cheats
    std::vector<std::uint32_t> fits;  // a mod: the installed updates it works with
    std::uint32_t required = 0;       // a DLC: the application version it needs
};

struct Plan {
    std::vector<std::string> mods;     // used
    std::vector<std::string> unset;    // used, and nobody knows which version they are for
    std::vector<std::uint64_t> dlc;    // used
    std::vector<Item> left;            // on, but left out: they do not fit (the game's Mods settings, DLC)
    std::vector<Item> blocking;        // chosen for the version, and they do not fit its update
    bool Starts() const { return blocking.empty(); }
};

inline Item ModItem(const std::string& name, const ModFit& fit, Why why) {
    Item item;
    item.mod = name;
    item.why = why;
    item.detected = fit.detected;
    item.fits = fit.fits;
    return item;
}

inline Plan Resolve(const Facts& facts, const Choice& choice) {
    Plan plan;
    if (choice.own_mods) {
        for (const std::string& name : choice.mods) {
            const ModFacts* mod = facts.FindMod(name);
            if (!mod) continue; // not there any more: the version says so on its own (game_versions.h)
            const ModFit fit = FitOf(facts, *mod, choice.update);
            if (fit.fit == Fit::no) {
                plan.blocking.push_back(ModItem(name, fit, Why::other_update));
                continue;
            }
            plan.mods.push_back(name);
            if (fit.fit == Fit::unknown) plan.unset.push_back(name);
        }
    } else {
        for (const std::string& name : choice.game_mods) {
            const ModFacts* mod = facts.FindMod(name);
            if (!mod) continue;
            const ModFit fit = FitOf(facts, *mod, choice.update);
            if (fit.fit == Fit::no) {
                plan.left.push_back(ModItem(name, fit, Why::other_update));
            } else if (fit.fit == Fit::unknown && choice.versions) {
                plan.left.push_back(ModItem(name, fit, Why::version_not_set));
            } else {
                plan.mods.push_back(name);
                if (fit.fit == Fit::unknown) plan.unset.push_back(name);
            }
        }
    }
    for (const Dlc& dlc : facts.dlc) {
        if (std::find(choice.dlc_off.begin(), choice.dlc_off.end(), dlc.title_id) != choice.dlc_off.end()) continue;
        if (DlcFits(facts, dlc, choice.update)) {
            plan.dlc.push_back(dlc.title_id);
            continue;
        }
        Item item;
        item.dlc = dlc.title_id;
        item.why = Why::needs_newer;
        item.required = dlc.required;
        plan.left.push_back(item);
    }
    return plan;
}

// What a plan does with one mod or DLC: the answer every screen shows (the version editor, the
// Mods screen) and the start keeps, so they can never disagree.
enum class Use : std::uint8_t {
    used,
    off,       // not chosen: the version (or the game's Mods settings) has it off
    left_out,  // chosen, and left out: it does not fit (the game's Mods settings, DLC)
    blocking,  // in the version's own list, and it does not fit: the version cannot start
};
inline Use ModUse(const Plan& plan, const std::string& name) {
    if (std::find(plan.mods.begin(), plan.mods.end(), name) != plan.mods.end()) return Use::used;
    for (const Item& item : plan.blocking)
        if (item.dlc == 0 && item.mod == name) return Use::blocking;
    for (const Item& item : plan.left)
        if (item.dlc == 0 && item.mod == name) return Use::left_out;
    return Use::off;
}
inline Use DlcUse(const Plan& plan, std::uint64_t title_id) {
    if (std::find(plan.dlc.begin(), plan.dlc.end(), title_id) != plan.dlc.end()) return Use::used;
    for (const Item& item : plan.left)
        if (item.dlc == title_id) return Use::left_out;
    return Use::off;
}

// The items of a choice that a switch to another update would leave behind: the version's own
// mods and the DLC it has on that do not fit that update. The editor asks before it turns them off.
inline std::vector<Item> Conflicts(const Facts& facts, Choice choice, std::uint32_t update) {
    choice.update = update;
    Plan plan = Resolve(facts, choice);
    std::vector<Item> items = std::move(plan.blocking);
    for (Item& item : plan.left)
        if (item.dlc != 0) items.push_back(std::move(item));
    return items;
}

// The game's mods that are on, by its Mods settings: none with its Mods switch off.
inline std::vector<std::string> GameModsOn(const std::vector<ModFacts>& mods, const std::vector<std::string>& off,
                                           bool switch_on) {
    std::vector<std::string> on;
    if (!switch_on) return on;
    for (const ModFacts& mod : mods)
        if (std::find(off.begin(), off.end(), mod.name) == off.end()) on.push_back(mod.name);
    return on;
}

// The updates an item works with, for a sentence: "3.0.3", "3.0.3 or 2.0.0", "no update".
inline std::string UpdatesText(const Facts& facts, const std::vector<std::uint32_t>& updates, const char* none = "no update",
                               const char* joiner = " or ") {
    std::string text;
    for (std::size_t i = 0; i < updates.size(); ++i) {
        const Build* build = facts.FindBuild(updates[i]);
        text += i == 0 ? "" : joiner;
        text += updates[i] == 0 ? std::string{none} : build && !build->label.empty() ? build->label : VersionLabel(updates[i]);
    }
    return text;
}

// In English, for the log and the error main.cpp shows when a start is refused.
inline std::string Describe(const Facts& facts, const Item& item) {
    if (item.dlc != 0) {
        char id[17];
        std::snprintf(id, sizeof(id), "%016llX", static_cast<unsigned long long>(item.dlc));
        return std::string{"DLC "} + id + " needs update " + VersionLabel(item.required) + " or newer";
    }
    if (item.why == Why::version_not_set) return "Mod " + item.mod + ": its version is not set (Works with)";
    if (item.fits.empty()) return "Mod " + item.mod + " is made for a version of the game that is not installed";
    return "Mod " + item.mod + (item.detected ? " is made for " : " works with ") + UpdatesText(facts, item.fits);
}

} // namespace Eden::Compat
