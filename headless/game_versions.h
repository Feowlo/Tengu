// SPDX-License-Identifier: GPL-3.0-or-later
// Game versions: several ways to start one game, chosen when it starts (Library > Game settings >
// Versions in the launcher). A version is a name, the game file to start, the update to apply (any
// installed one, or none), the DLC left out, the mods used and where its save data is kept:
//
//   - its update: exactly that one is applied, whether it is in the updates folder or inside a game
//     file. Eden's patch manager takes "Update!<version>" in the game's disabled list as "this
//     update and no other" (file_sys/patch_manager.cpp); no update is "Update", "Update (NAND)" and
//     "Update (SDMC)" there.
//   - its DLC: every installed DLC unless the version leaves it out ("DLC@<title ID>" in the disabled
//     list, hle/service/aoc/addon_content_manager.cpp), so DLC added later is on everywhere.
//   - its mods: the ones it names, or the game's own Mods settings; either way only those that fit
//     its update (content_compat.h: a version whose own mods do not fit does not start; the game's
//     Mods settings lose the ones that do not fit, and in a game with versions those whose version
//     nobody set).
//   - its DLC, minus any its update is too old for (content_compat.h).
//   - its save data: the game's usual save ("main"), or a folder of its own beside it, named
//     "<title ID>.version-<key>" (FileSys::SaveDataFactory::SetTitleSaveSuffix). A version's own
//     folder is keyed by the version's ID, which is never given again, so a removed version's save
//     stays where it is and no later version opens it. Two versions can share a folder by naming
//     the same key.
//
// A game with two or more installed updates and no versions of the player's own gets one version
// per update, newest first: the newest keeps the usual save, the others have their own; each uses
// the game's Mods settings, which gives it only the mods known to fit its update (a mod made for
// 3.0.3 is never loaded by the 4.0.1 one). Those are rebuilt as updates come and go ("automatic")
// until the player changes any of them. With one update or none, and no versions of the player's,
// a game has no versions and starts exactly as it always did.
//
// Stored in the settings folder's game-versions.json (one entry per game, by title ID):
//
//   {"version": 1, "games": {"0100000000010000": {
//       "automatic": false,   // made from the installed updates; false: the player's (even with no versions)
//       "next": 3,            // the number the next new version's ID gets
//       "last": "2",          // the version started last: chosen first in the picker
//       "versions": [{
//           "id": "2",              // kept for good: names its save folder
//           "name": "",             // empty: named after its update and mods
//           "base": "",             // the game file (in roms/) to start; empty: the library's file
//           "boot": "Game.xci",     // the file that is started (the one holding its update)
//           "update": 196608,       // the update's version number; 0: no update
//           "update_label": "3.0.3",
//           "dlc_off": ["0100000000011001"],
//           "mods": ["Some mod"],   // absent: the game's own Mods settings
//           "save": "2",            // "main": the usual save; otherwise a version's folder key
//           "tile": false           // a tile of its own on the PS5 home screen (home_tiles.h)
//       }]}}}
//
// The launcher writes it; main.cpp reads it when a game starts. Nothing here needs the emulator.
#pragma once
#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdlib>
#include <sys/stat.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "content_compat.h"
#include "package_kind.h"
#include "settings_store.h"
#include "storage_paths.h"

namespace Eden::GameVersions {

inline constexpr const char* kMainSave = "main";
// A PS5 home screen tile of one version: its game's file with this and the version's ID after it,
// as the tile's --rom (home_tiles.h keeps tiles by that name).
inline constexpr std::string_view kTileMark = "?version=";

struct Version {
    std::string id;
    std::string name;   // empty: named after its update and mods
    std::string base;   // empty: the library's file of the game
    std::string boot;   // the file started, as the launcher found it; empty: base
    std::uint32_t update = 0;
    std::string update_label;
    std::vector<std::uint64_t> dlc_off;
    bool own_mods = false;          // false: the game's own Mods settings
    std::vector<std::string> mods;  // the mods it uses when own_mods
    std::string save = kMainSave;
    bool tile = false;
};

struct Title {
    bool automatic = false;
    bool own = false; // the player's list (kept even when the player removed every version)
    int next = 1;
    std::string last;
    std::vector<Version> versions;

    const Version* Find(std::string_view id) const {
        for (const Version& version : versions)
            if (version.id == id) return &version;
        return nullptr;
    }
};

// An update that is installed for a game: in the updates folder (file empty) or inside a game file.
struct Installed {
    std::uint32_t version = 0;
    std::string label;  // "3.0.3"
    std::string file;   // the game file (name in roms/) that holds it; empty: the updates folder
};

// A game's updates as its versions see them: newest first, each once; one both in the updates folder and in a file is
// the folder's (the patch manager looks there first). `game`: the file the game starts from. When that is a .nup with
// its updates inside, only those are updates of it: one in a file of its own is a patch on another kind of file.
inline void SettleUpdates(std::vector<Installed>& updates, const std::string& game) {
    const bool nup = game.size() > 4 && Package::ByName(game) == Package::Kind::nup;
    if (nup && std::any_of(updates.begin(), updates.end(), [&](const Installed& update) { return update.file == game; }))
        std::erase_if(updates, [&](const Installed& update) { return update.file != game; });
    std::stable_sort(updates.begin(), updates.end(), [](const Installed& a, const Installed& b) {
        return a.version != b.version ? a.version > b.version : a.file.empty() && !b.file.empty();
    });
    updates.erase(std::unique(updates.begin(), updates.end(),
                              [](const Installed& a, const Installed& b) { return a.version == b.version; }),
                  updates.end());
}

inline std::string StoreFile() { return ConfigFile("game-versions.json"); }

inline std::string TitleKey(std::uint64_t title_id) { return Settings::TitleKey(title_id); }

// An update's version number as the original console shows it: "3.0.3".
inline std::string Label(std::uint32_t version) {
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u", (version >> 26) & 0x3F, (version >> 20) & 0x3F, (version >> 16) & 0xF);
    return text;
}

// The save folder suffix of a version (SaveDataFactory::SetTitleSaveSuffix); empty: the usual save.
inline std::string SaveSuffix(const Version& version) {
    if (version.save.empty() || version.save == kMainSave) return {};
    return ".version-" + version.save;
}

// A version's name where the player gave none: its update, then its own mods.
inline std::string ShownName(const Version& version, const std::string& no_update) {
    if (!version.name.empty()) return version.name;
    std::string name = version.update ? "v" + version.update_label : no_update;
    if (version.own_mods && !version.mods.empty()) {
        name += " · ";
        for (std::size_t i = 0; i < version.mods.size(); ++i) name += (i ? ", " : "") + version.mods[i];
    }
    return name;
}

// One entry for each save of a game, as the player set its versions up: in the order of the list, each named after the
// first version that uses it. `kept`: the saves (SaveSuffix) with something known of them. Of versions made from the
// installed updates only those show, of the player's own all. A save that no version uses is not among them. Alone it has no
// name: it is the game's.
struct ShownSave {
    std::string suffix, name;
};
inline std::vector<ShownSave> ShownSaves(const Title& title, const std::vector<std::string>& kept, const std::string& no_update) {
    std::vector<ShownSave> shown;
    for (const Version& version : title.versions) {
        const std::string suffix = SaveSuffix(version);
        if (!title.own && std::find(kept.begin(), kept.end(), suffix) == kept.end()) continue;
        if (std::none_of(shown.begin(), shown.end(), [&](const ShownSave& save) { return save.suffix == suffix; }))
            shown.push_back({suffix, ShownName(version, no_update)});
    }
    if (shown.empty()) shown.push_back({});
    if (shown.size() == 1) shown.front().name.clear();
    return shown;
}

// A folder key the save data path can take: letters, digits and '-'.
inline bool ValidKey(std::string_view key) {
    return !key.empty() && key.size() <= 32 &&
           std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; });
}

namespace Detail {
using Json = Settings::Json;
inline Json Read(const std::string& file) {
    std::string text;
    if (!Settings::ReadFile(file, text)) return Json::object();
    Json document = Json::parse(text, nullptr, false);
    return document.is_object() ? document : Json::object();
}
inline std::string Text(const Json& object, const char* key) {
    return object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : std::string{};
}
} // namespace Detail

inline Title LoadFrom(const Settings::Json& document, std::uint64_t title_id) { // the whole file, for many games at once
    using Detail::Json;
    Title title;
    if (!title_id) return title;
    const Json::json_pointer at("/games/" + TitleKey(title_id));
    if (!document.contains(at) || !document.at(at).is_object()) return title;
    const Json& game = document.at(at);
    title.automatic = game.contains("automatic") && game["automatic"].is_boolean() && game["automatic"].get<bool>();
    title.own = !title.automatic;
    title.next = game.contains("next") && game["next"].is_number_integer() ? std::max(1, game["next"].get<int>()) : 1;
    title.last = Detail::Text(game, "last");
    if (!game.contains("versions") || !game["versions"].is_array()) return title;
    for (const Json& entry : game["versions"]) {
        if (!entry.is_object()) continue;
        Version version;
        version.id = Detail::Text(entry, "id");
        if (!ValidKey(version.id) || title.Find(version.id)) continue;
        version.name = Detail::Text(entry, "name");
        // Names made by 486 and 487 have the dot of ShownName read as two letters.
        for (std::size_t at; (at = version.name.find("\xc3\x82\xc2\xb7")) != std::string::npos;) version.name.erase(at, 2);
        version.base = Detail::Text(entry, "base");
        version.boot = Detail::Text(entry, "boot");
        if (entry.contains("update") && entry["update"].is_number_unsigned())
            version.update = entry["update"].get<std::uint32_t>();
        version.update_label = Detail::Text(entry, "update_label");
        if (entry.contains("dlc_off") && entry["dlc_off"].is_array())
            for (const Json& dlc : entry["dlc_off"])
                if (dlc.is_string()) {
                    const std::string text = dlc.get<std::string>();
                    if (const std::uint64_t id = std::strtoull(text.c_str(), nullptr, 16); id != 0)
                        version.dlc_off.push_back(id);
                }
        version.own_mods = entry.contains("mods") && entry["mods"].is_array();
        if (version.own_mods)
            for (const Json& mod : entry["mods"])
                if (mod.is_string()) version.mods.push_back(mod.get<std::string>());
        version.save = Detail::Text(entry, "save");
        if (version.save != kMainSave && !ValidKey(version.save)) version.save = version.id;
        version.tile = entry.contains("tile") && entry["tile"].is_boolean() && entry["tile"].get<bool>();
        title.versions.push_back(std::move(version));
    }
    return title;
}

inline Title Load(std::uint64_t title_id, const std::string& file = StoreFile()) { return LoadFrom(Detail::Read(file), title_id); }

// Writes a game's versions; with none (and not the player's empty list) the game's entry goes: it
// starts as it always did.
inline bool Store(std::uint64_t title_id, const Title& title, const std::string& file = StoreFile()) {
    using Detail::Json;
    if (!title_id) return false;
    Json document = Detail::Read(file);
    document["version"] = 1;
    if (!document.contains("games") || !document["games"].is_object()) document["games"] = Json::object();
    const std::string key = TitleKey(title_id);
    if (title.versions.empty() && !title.own) {
        document["games"].erase(key);
    } else {
        Json game = Json::object();
        game["automatic"] = title.automatic;
        game["next"] = title.next;
        game["last"] = title.last;
        Json list = Json::array();
        for (const Version& version : title.versions) {
            Json entry = Json::object();
            entry["id"] = version.id;
            entry["name"] = version.name;
            entry["base"] = version.base;
            entry["boot"] = version.boot;
            entry["update"] = version.update;
            entry["update_label"] = version.update_label;
            Json dlc = Json::array();
            for (const std::uint64_t id : version.dlc_off) dlc.push_back(TitleKey(id));
            entry["dlc_off"] = std::move(dlc);
            if (version.own_mods) entry["mods"] = version.mods;
            entry["save"] = version.save;
            entry["tile"] = version.tile;
            list.push_back(std::move(entry));
        }
        game["versions"] = std::move(list);
        document["games"][key] = std::move(game);
    }
    (void)mkdir(ConfigDir().c_str(), 0777);
    return Settings::WriteFile(file, document.dump(2, ' ', false, Json::error_handler_t::replace) + "\n");
}

// One version per installed update, newest first (updates sorted that way): the newest keeps the
// usual save, the others have their own. All follow the game's Mods settings, which the rules of
// content_compat.h narrow to the mods that fit each one's update.
inline Title Automatic(const std::vector<Installed>& updates) {
    Title title;
    title.automatic = true;
    for (std::size_t i = 0; i < updates.size(); ++i) {
        Version version;
        version.id = "u" + std::to_string(updates[i].version);
        if (title.Find(version.id)) continue;
        version.update = updates[i].version;
        version.update_label = updates[i].label;
        version.own_mods = false;
        version.save = i == 0 ? std::string{kMainSave} : version.id;
        title.versions.push_back(std::move(version));
    }
    return title;
}

// The versions a game has now, given its installed updates (newest first). Automatic versions
// follow the updates; the player's own stay as they are. *changed: what is stored has to change.
inline Title Current(const Title& stored, const std::vector<Installed>& updates, bool* changed = nullptr) {
    if (changed) *changed = false;
    if (stored.own) return stored;
    Title now = updates.size() >= 2 ? Automatic(updates) : Title{};
    now.next = stored.next;
    if (now.Find(stored.last)) now.last = stored.last;
    // The tile choices of automatic versions stay with their version.
    for (Version& version : now.versions)
        if (const Version* before = stored.Find(version.id)) version.tile = before->tile;
    const auto same = [](const Version& a, const Version& b) {
        return a.id == b.id && a.update == b.update && a.update_label == b.update_label && a.save == b.save &&
               a.own_mods == b.own_mods && a.tile == b.tile;
    };
    const bool differs = now.versions.size() != stored.versions.size() ||
                         !std::equal(now.versions.begin(), now.versions.end(), stored.versions.begin(), same) ||
                         now.last != stored.last;
    if (changed) *changed = differs;
    return now;
}

// The version a start uses: the one asked for, else the last one started, else the first.
inline const Version* Chosen(const Title& title, std::string_view wanted) {
    if (title.versions.empty()) return nullptr;
    if (const Version* version = title.Find(wanted)) return version;
    if (const Version* version = title.Find(title.last)) return version;
    return &title.versions.front();
}

// The version the library shows: the update of the version that starts, or of a game without versions of its own the
// newest there is (`updates`, newest first), which may lie inside the game's own file. (The file's control data is its base
// game's and says 1.0.0 whatever is packed with it.) Without an update it stays as it is.
template <class Updates>
void ShowUpdate(const Title& title, const Updates& updates, std::string* shown) {
    const Version* runs = Chosen(title, {});
    if (runs != nullptr && runs->update == 0) return;
    std::string label = runs != nullptr ? runs->update_label : std::string{};
    for (const auto& update : updates)
        if (label.empty() && (runs == nullptr || update.version == runs->update)) label = update.label;
    if (!label.empty()) *shown = label;
}

// What Eden's disabled add-on list gets for a version: its update and its DLC (mods apart).
inline std::vector<std::string> DisabledAddOns(const Version& version) {
    std::vector<std::string> keys;
    if (version.update == 0) {
        keys.insert(keys.end(), {"Update", "Update (NAND)", "Update (SDMC)"});
    } else {
        keys.push_back("Update!" + std::to_string(version.update));
    }
    for (const std::uint64_t dlc : version.dlc_off) keys.push_back("DLC@" + TitleKey(dlc));
    return keys;
}

// How a start of the game goes by the rules of content_compat.h: the version's update, mods and
// DLC (none: a game without versions, started with launch_update), and the game's Mods settings.
inline Compat::Choice ChoiceFor(std::uint64_t title_id, const Compat::Facts& facts, const Version* version,
                                std::uint32_t launch_update, bool has_versions) {
    Compat::Choice choice;
    choice.update = version ? version->update : launch_update;
    choice.own_mods = version && version->own_mods;
    if (choice.own_mods) choice.mods = version->mods;
    if (version) choice.dlc_off = version->dlc_off;
    choice.versions = has_versions;
    choice.game_mods = Compat::GameModsOn(facts.mods, LoadDisabledMods(title_id), LoadModsEnabled(title_id));
    return choice;
}

// The game's mods with what they work with, the player's Works with included (root: mods/).
inline std::vector<Compat::ModFacts> ModFacts(const std::string& root, std::uint64_t title_id) {
    return Compat::ReadMods(root, title_id, LoadModWorksWith(title_id));
}
// The same, of the mods as already listed (mods.h List).
inline std::vector<Compat::ModFacts> ModFacts(const std::vector<Mods::Mod>& mods, std::uint64_t title_id) {
    return Compat::ReadMods(mods, LoadModWorksWith(title_id));
}

// A tile's --rom: the game file's path with the version after it ("...Game.nsp?version=2").
inline std::string TileRom(const std::string& rom, const std::string& id) { return rom + std::string{kTileMark} + id; }
// The other way: the path, and the version (empty when it names none).
inline std::pair<std::string, std::string> SplitTileRom(std::string_view rom) {
    const std::size_t at = rom.rfind(kTileMark);
    if (at == std::string_view::npos) return {std::string{rom}, {}};
    const std::string id{rom.substr(at + kTileMark.size())};
    if (!ValidKey(id)) return {std::string{rom}, {}};
    return {std::string{rom.substr(0, at)}, id};
}

} // namespace Eden::GameVersions
