// SPDX-License-Identifier: GPL-3.0-or-later
// Player profiles: who is playing, so two people keep their own save data in the same game.
//
// A profile is one of the emulated console's users. Eden keeps up to eight in profiles.dat and
// stores a game's account save data under the user's ID (nand/user/save/0000000000000000/<ID>/
// <title>), so separate saves need nothing more than choosing the user before a game starts. This
// header reads and writes that file in Eden's own layout (a 0x10-byte header, then eight entries of
// 0xC8 bytes: the ID twice, a time stamp, a 32-byte name and 0x80 bytes of other data, kept as they
// are), and keeps the choice in the settings file:
//
//   "profiles": {"current": "<ID>", "first": "<ID>", "users": {"<PS5 user>": "<ID>"}, "hidden": ["<ID>"]}
//   "profile_settings": {"<ID>": {...the settings of a profile that is not the first...}}
//   "character": {"id": "vesper", "name": "..."}   the character this profile's player chose, and the name
//                                                  they gave it: among the settings of each profile
//
// "current" is the profile games start with. "users" remembers which profile each PS5 user chose
// last; that profile is the one the menu opens with for that user, and one who comes for the first
// time gets a profile of their own (Arrive). "hidden" are those the main picker leaves out (SetHidden). "first" is the profile that
// existed before profiles could be chosen: everything saved until then is its own, the recently
// played games and the settings included, so nothing moves and nothing is lost. Every profile has
// its own settings (settings_store.h, Settings::Load): the ones under Settings and each game's own.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>
#include "settings_store.h"
#include "storage_paths.h"

namespace Eden::Profiles {
inline constexpr std::size_t kMax = 8;
inline constexpr std::size_t kNameBytes = 32;
inline constexpr std::size_t kHeaderBytes = 0x10;
inline constexpr std::size_t kEntryBytes = 0xC8;
inline constexpr std::size_t kFileBytes = kHeaderBytes + kMax * kEntryBytes;

struct Profile {
    std::array<std::uint8_t, 16> id{};
    std::string name;
    // The time stamp and the data Eden keeps with a user (its icon among it), as read.
    std::array<std::uint8_t, kEntryBytes - 16 - 16 - kNameBytes> rest{};

    // The ID as Eden's save paths spell it: the upper 64 bits, then the lower.
    std::string Key() const {
        std::uint64_t low = 0, high = 0;
        std::memcpy(&low, id.data(), sizeof(low));
        std::memcpy(&high, id.data() + 8, sizeof(high));
        char text[33];
        std::snprintf(text, sizeof(text), "%016llX%016llX", static_cast<unsigned long long>(high),
                      static_cast<unsigned long long>(low));
        return text;
    }
    bool Valid() const {
        return std::any_of(id.begin(), id.end(), [](std::uint8_t byte) { return byte != 0; });
    }
};

inline std::string File() {
    return UserDir() + "/nand/system/save/8000000000000010/su/avators/profiles.dat";
}

// A name as the file holds it: at most 31 bytes, cut at a whole UTF-8 character.
inline std::string FitName(std::string_view name, std::size_t most = kNameBytes - 1) {
    std::string fitted(name.substr(0, std::min(name.size(), most)));
    while (!fitted.empty() && name.size() > fitted.size() &&
           (static_cast<unsigned char>(name[fitted.size()]) & 0xC0) == 0x80)
        fitted.pop_back();
    return fitted;
}

// The profiles of a file, in Eden's order (the file's, without its empty entries). Empty when
// there is no file yet, or one that is not Eden's.
// A read that fails is tried again, then "<file>.bak" is taken, which Write keeps beside it: one failed read looked like "no user yet", and
// the next write replaced every user, whose saves then seemed gone.
inline bool ReadBytes(const std::string& file, std::array<char, kFileBytes>& data) {
    for (int again = 0; again < 5; ++again) {
        std::ifstream in(file, std::ios::binary);
        if (in.read(data.data(), data.size())) return true;
        if (access(file.c_str(), F_OK) != 0) break;
        usleep(60'000);
    }
    std::ifstream in(file + ".bak", std::ios::binary);
    return static_cast<bool>(in.read(data.data(), data.size()));
}
inline std::vector<Profile> Read(const std::string& file = File()) {
    std::vector<Profile> profiles;
    std::array<char, kFileBytes> data{};
    if (!ReadBytes(file, data)) return profiles;
    for (std::size_t index = 0; index < kMax; ++index) {
        const char* entry = data.data() + kHeaderBytes + index * kEntryBytes;
        Profile profile;
        std::memcpy(profile.id.data(), entry, 16);
        if (!profile.Valid()) continue;
        const char* name = entry + 32 + 8;
        profile.name.assign(name, strnlen(name, kNameBytes));
        // The time stamp sits before the name and the other data after it.
        std::memcpy(profile.rest.data(), entry + 32, 8);
        std::memcpy(profile.rest.data() + 8, entry + 32 + 8 + kNameBytes, profile.rest.size() - 8);
        profiles.push_back(std::move(profile));
    }
    return profiles;
}

// Writes the file whole, beside the old one first, so a failure leaves the old one.
inline bool Write(const std::vector<Profile>& profiles, const std::string& file = File()) {
    if (profiles.empty() || profiles.size() > kMax) return false;
    std::array<char, kFileBytes> data{};
    for (std::size_t index = 0; index < profiles.size(); ++index) {
        const Profile& profile = profiles[index];
        if (!profile.Valid() || profile.name.empty()) return false;
        char* entry = data.data() + kHeaderBytes + index * kEntryBytes;
        std::memcpy(entry, profile.id.data(), 16);
        std::memcpy(entry + 16, profile.id.data(), 16);
        std::memcpy(entry + 32, profile.rest.data(), 8);
        const std::string name = FitName(profile.name);
        std::memcpy(entry + 32 + 8, name.data(), name.size());
        std::memcpy(entry + 32 + 8 + kNameBytes, profile.rest.data() + 8, profile.rest.size() - 8);
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(file).parent_path(), error);
    const std::string_view bytes(data.data(), data.size());
    if (!Settings::WriteFile(file, bytes)) return false;
    (void)Settings::WriteFile(file + ".bak", bytes);
    return true;
}

// A profile with a new ID.
inline Profile Make(std::string_view name) {
    Profile profile;
    profile.name = FitName(name);
    std::random_device device;
    do {
        for (std::size_t at = 0; at < profile.id.size(); at += 4) {
            const std::uint32_t value = device();
            std::memcpy(profile.id.data() + at, &value, 4);
        }
    } while (!profile.Valid());
    return profile;
}

inline int IndexOf(const std::vector<Profile>& profiles, std::string_view key) {
    for (std::size_t index = 0; index < profiles.size(); ++index)
        if (profiles[index].Key() == key) return static_cast<int>(index);
    return -1;
}

// "User 2": the first such name from the number they would be that no profile has.
inline std::string FreeName(const std::vector<Profile>& profiles) {
    for (std::size_t number = profiles.size() + 1;; ++number) {
        const std::string name = "User " + std::to_string(number);
        if (std::none_of(profiles.begin(), profiles.end(), [&](const Profile& p) { return p.name == name; }))
            return name;
    }
}

// A typed name without the spaces around it and without line breaks and the like.
inline std::string CleanName(std::string_view typed) {
    std::string name;
    for (const char c : typed)
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) name += c;
    const std::size_t from = name.find_first_not_of(' ');
    return from == std::string::npos ? std::string{} : name.substr(from, name.find_last_not_of(' ') - from + 1);
}

// `name`, or with a number after it when a profile other than `self` has it already: "Alex 2".
inline std::string UniqueName(const std::vector<Profile>& profiles, std::string_view name, int self = -1) {
    std::string unique = FitName(name);
    const auto taken = [&] {
        for (std::size_t index = 0; index < profiles.size(); ++index)
            if (static_cast<int>(index) != self && profiles[index].name == unique) return true;
        return false;
    };
    for (int number = 2; taken(); ++number) {
        const std::string suffix = " " + std::to_string(number);
        unique = FitName(name, kNameBytes - 1 - suffix.size()) + suffix;
    }
    return unique;
}

// What became of a typed name: as typed, cut to what the file holds, numbered as another profile has
// it, or nothing (no name in it: the old one stays).
enum class Named { typed, cut, numbered, empty };
inline Named SetName(std::vector<Profile>& profiles, std::size_t index, std::string_view typed) {
    const std::string wanted = CleanName(typed);
    if (wanted.empty() || index >= profiles.size()) return Named::empty;
    const std::string fitted = CleanName(FitName(wanted));
    profiles[index].name = UniqueName(profiles, fitted, static_cast<int>(index));
    return profiles[index].name != fitted ? Named::numbered : fitted != wanted ? Named::cut : Named::typed;
}

// ---- the choice, in the settings file ----

inline std::string SettingsValue(const Settings::Json& document, const char* pointer) {
    return Settings::String(document, Settings::Json::json_pointer(pointer));
}

// The users whose save folders are there (nand/user/save/0000000000000000/<ID>), for a list that is gone: their saves are found again
// under new names.
inline std::vector<Profile> FromSaves(const std::string& file) {
    std::vector<Profile> found;
    std::filesystem::path nand(file);
    for (int up = 0; up < 6; ++up) nand = nand.parent_path();
    std::error_code error;
    for (std::filesystem::directory_iterator at(nand / "user/save/0000000000000000", error), end; !error && at != end; at.increment(error)) {
        const std::string key = at->path().filename().string();
        std::error_code inside;
        if (found.size() == kMax || key.size() != 32 || key.find_first_not_of("0123456789ABCDEF") != std::string::npos ||
            std::filesystem::is_empty(at->path(), inside) || inside)
            continue;
        Profile profile;
        const std::uint64_t high = std::strtoull(key.substr(0, 16).c_str(), nullptr, 16), low = std::strtoull(key.c_str() + 16, nullptr, 16);
        std::memcpy(profile.id.data(), &low, sizeof(low));
        std::memcpy(profile.id.data() + 8, &high, sizeof(high));
        profile.name = "User " + std::to_string(found.size() + 1);
        if (profile.Valid()) found.push_back(std::move(profile));
    }
    return found;
}

// What the menu and the games use: the profiles, and which one is chosen. It makes sure there is
// a file with one profile at least, and settles the choice: the one saved, else the one this PS5
// user chose last, else the first. `user` is the PS5 user in front (negative: unknown).
struct State {
    std::vector<Profile> profiles;
    int current = 0;
};
//
// chosen_now: who said they are playing when the app opened (player_start.h). They stay it until it is opened again,
// whichever profile the PS5 user in front chose before. A buffer that never moves: src/lifecycle.c reads it.
inline std::array<char, 33> chosen_now{};
inline void SetChosenNow(std::string_view key) {
    chosen_now = {};
    std::copy_n(key.begin(), std::min(key.size(), chosen_now.size() - 1), chosen_now.begin());
}
inline State Resolve(int user = -1, const std::string& file = File(),
                     const std::string& settings = SettingsFile()) {
    State state;
    state.profiles = Read(file);
    if (state.profiles.empty()) {
        // Before any game ran: the profile Eden would have made on the first one.
        state.profiles = FromSaves(file);
        if (state.profiles.empty()) state.profiles.push_back(Make("User 1"));
        if (!Write(state.profiles, file)) return state;
    } else if (access((file + ".bak").c_str(), F_OK) != 0) {
        (void)Write(state.profiles, file); // (the first start with a version that keeps one)
    }
    Settings::Json document = Settings::LoadWhole(settings);
    const std::string saved = SettingsValue(document, "/profiles/current");
    const std::string first = SettingsValue(document, "/profiles/first");
    const std::string users = user >= 0 ? "/profiles/users/" + std::to_string(user) : std::string{};
    int chosen = -1;
    // A PS5 user who chose a profile before gets it back, whoever played last.
    if (!users.empty()) chosen = IndexOf(state.profiles, SettingsValue(document, users.c_str()));
    if (const int now = user >= 0 ? IndexOf(state.profiles, chosen_now.data()) : -1; now >= 0) chosen = now;
    if (chosen < 0) chosen = IndexOf(state.profiles, saved);
    if (chosen < 0) chosen = 0;
    state.current = chosen;
    const std::string key = state.profiles[static_cast<std::size_t>(chosen)].Key();
    // The profile that was there before profiles could be chosen owns what was saved until then.
    const std::string owner = first.empty() ? state.profiles.front().Key() : first;
    if (saved != key || first != owner) {
        document["version"] = 1;
        document["profiles"]["current"] = key;
        document["profiles"]["first"] = owner;
        (void)Settings::WriteWhole(document, settings);
    }
    return state;
}

// ---- hidden: left out of the main picker, everything of theirs kept ----
//
// One list for the app, of keys; a file without it hides nobody. Never everybody: were all of them in it (somebody was
// taken off the list), the first one shows.
inline std::vector<bool> Hidden(const std::vector<Profile>& profiles, const std::string& settings = SettingsFile()) {
    const Settings::Json whole = Settings::LoadWhole(settings);
    const Settings::Json::json_pointer at("/profiles/hidden");
    std::vector<bool> hidden(profiles.size(), false);
    if (whole.contains(at) && whole.at(at).is_array())
        for (const auto& key : whole.at(at))
            if (const int index = key.is_string() ? IndexOf(profiles, key.get<std::string>()) : -1; index >= 0)
                hidden[static_cast<std::size_t>(index)] = true;
    if (!hidden.empty() && std::find(hidden.begin(), hidden.end(), false) == hidden.end()) hidden.front() = false;
    return hidden;
}
// False: not saved, or nobody would be left in the picker.
inline bool SetHidden(const std::vector<Profile>& profiles, std::size_t index, bool hide, const std::string& settings = SettingsFile()) {
    std::vector<bool> hidden = Hidden(profiles, settings);
    if (index >= hidden.size()) return false;
    if (hidden[index] == hide) return true;
    hidden[index] = hide;
    if (std::find(hidden.begin(), hidden.end(), false) == hidden.end()) return false;
    Settings::Json whole = Settings::LoadWhole(settings);
    Settings::Json keys = Settings::Json::array();
    for (std::size_t at = 0; at < hidden.size(); ++at)
        if (hidden[at]) keys.push_back(profiles[at].Key());
    whole["version"] = 1;
    whole["profiles"]["hidden"] = std::move(keys);
    return Settings::WriteWhole(whole, settings);
}

// ---- "Not in my games": users one user does not want offered in the games they play ----
//
// /profiles/not_in_games: a user's key to the keys of those left out; nobody without it. It only hides (listed_users.h).
inline std::vector<bool> NotInGames(const std::vector<Profile>& profiles, std::string_view owner,
                                    const std::string& settings = SettingsFile()) {
    std::vector<bool> out(profiles.size(), false);
    const Settings::Json whole = Settings::LoadWhole(settings);
    const Settings::Json::json_pointer at("/profiles/not_in_games");
    if (!whole.contains(at) || !whole.at(at).is_object()) return out;
    const auto list = whole.at(at).find(std::string{owner});
    if (list == whole.at(at).end() || !list->is_array()) return out;
    for (const auto& key : *list)
        if (const int index = key.is_string() ? IndexOf(profiles, key.get<std::string>()) : -1; index >= 0)
            out[static_cast<std::size_t>(index)] = profiles[static_cast<std::size_t>(index)].Key() != owner; // (never oneself)
    return out;
}
inline bool SetNotInGames(const std::vector<Profile>& profiles, std::size_t owner, std::size_t other, bool left_out,
                          const std::string& settings = SettingsFile()) {
    if (owner >= profiles.size() || other >= profiles.size() || owner == other) return false;
    const std::string key = profiles[owner].Key();
    std::vector<bool> out = NotInGames(profiles, key, settings);
    if (out[other] == left_out) return true;
    out[other] = left_out;
    Settings::Json keys = Settings::Json::array();
    for (std::size_t at = 0; at < out.size(); ++at)
        if (out[at]) keys.push_back(profiles[at].Key());
    Settings::Json whole = Settings::LoadWhole(settings);
    whole["version"] = 1;
    auto& lists = whole["profiles"]["not_in_games"];
    if (!lists.is_object()) lists = Settings::Json::object();
    if (keys.empty()) lists.erase(key);
    else lists[key] = std::move(keys);
    return Settings::WriteWhole(whole, settings);
}

// Chooses a profile, and remembers it for the PS5 user in front.
inline bool Choose(const Profile& profile, int user = -1, const std::string& settings = SettingsFile()) {
    Settings::Json document = Settings::LoadWhole(settings);
    document["version"] = 1;
    document["profiles"]["current"] = profile.Key();
    if (SettingsValue(document, "/profiles/first").empty()) document["profiles"]["first"] = profile.Key();
    if (user >= 0) document["profiles"]["users"][std::to_string(user)] = profile.Key();
    if (!Settings::WriteWhole(document, settings)) return false;
    if (chosen_now[0] != 0) SetChosenNow(profile.Key());
    return true;
}

// A new profile starts with the settings of the one that made it (its recently played games, its
// character and its save data stay its own): nobody has to set the picture up again.
inline bool Seed(const Profile& profile, const std::string& settings = SettingsFile()) {
    Settings::Json from = Settings::Load(settings);
    for (const char* key : Settings::kSharedKeys) from.erase(key);
    from.erase("library");
    from.erase("character");
    Settings::Json whole = Settings::LoadWhole(settings);
    whole["version"] = 1;
    whole["profile_settings"][profile.Key()] = std::move(from);
    return Settings::WriteWhole(whole, settings);
}

// The PS5 user who started the app (their name as the PS5 has it), before Resolve. One who is new
// here gets a profile of their own when other PS5 users have theirs: playing on with the one chosen
// last was playing in somebody else's save data. The very first PS5 user keeps the profile that is
// there, and a profile without a PS5 user that already has the newcomer's name is taken to be theirs
// (New profile offers the names of the users signed in). Nothing that exists is moved or changed.
enum class Arrival {
    known,   // has a profile already (or had one that was taken off the list), or is not known to the PS5
    first,   // the first PS5 user: the profile that was there is theirs
    linked,  // the profile with their name
    made,    // a new one
    full,    // eight there are: the one chosen last, as before
    failed,  // could not be written: likewise
};
inline Arrival Arrive(int user, std::string_view name, const std::string& file = File(),
                      const std::string& settings = SettingsFile()) {
    if (user < 0) return Arrival::known;
    State state = Resolve(-1, file, settings);  // (a file with a profile, and whose the old settings are)
    if (state.profiles.empty()) return Arrival::failed;
    const Settings::Json whole = Settings::LoadWhole(settings);
    const Settings::Json::json_pointer at("/profiles/users");
    const Settings::Json users = whole.contains(at) && whole.at(at).is_object() ? whole.at(at) : Settings::Json::object();
    if (users.contains(std::to_string(user))) return Arrival::known;
    std::vector<int> owned;
    for (const auto& [id, key] : users.items())
        if (key.is_string()) owned.push_back(IndexOf(state.profiles, key.get<std::string>()));
    const auto has_user = [&](std::size_t index) {
        return std::find(owned.begin(), owned.end(), static_cast<int>(index)) != owned.end();
    };
    if (std::none_of(owned.begin(), owned.end(), [](int index) { return index >= 0; }))
        return Choose(state.profiles[static_cast<std::size_t>(state.current)], user, settings) ? Arrival::first : Arrival::failed;
    const std::string wanted = CleanName(FitName(CleanName(name)));
    for (std::size_t index = 0; !wanted.empty() && index < state.profiles.size(); ++index)
        if (state.profiles[index].name == wanted && !has_user(index))
            return Choose(state.profiles[index], user, settings) ? Arrival::linked : Arrival::failed;
    if (state.profiles.size() >= kMax) return Arrival::full;
    const Profile made = Make(wanted.empty() ? FreeName(state.profiles) : UniqueName(state.profiles, wanted));
    state.profiles.push_back(made);
    if (!Write(state.profiles, file)) return Arrival::failed;
    (void)Seed(made, settings);
    return Choose(made, user, settings) ? Arrival::made : Arrival::failed;
}

// ---- the character, and the picture ----

// The character a profile's player chose (the name of its folder, empty: none yet) and the name they
// gave it (empty: none, and none is made up).
struct Character {
    std::string id, name;
};
inline Settings::Json::json_pointer CharacterAt(const Settings::Json& whole, std::string_view key) {
    const bool first = SettingsValue(whole, "/profiles/first") == key;
    return Settings::Json::json_pointer(first ? "/character" : "/profile_settings/" + std::string(key) + "/character");
}
inline Character LoadCharacter(std::string_view key, const std::string& settings = SettingsFile()) {
    const Settings::Json whole = Settings::LoadWhole(settings);
    const auto at = CharacterAt(whole, key);
    return {Settings::String(whole, at / "id"), Settings::String(whole, at / "name")};
}
inline bool SaveCharacter(std::string_view key, const Character& character, const std::string& settings = SettingsFile()) {
    Settings::Json whole = Settings::LoadWhole(settings);
    const auto at = CharacterAt(whole, key);
    whole["version"] = 1;
    whole[at] = {{"id", character.id}, {"name", FitName(CleanName(character.name))}};
    return Settings::WriteWhole(whole, settings);
}

// A profile's own picture, where Eden and so every game reads it: beside profiles.dat, by its ID.
inline std::string PictureFile(const Profile& profile, const std::string& file = File(), const char* end = ".jpg") {
    std::string name;
    for (std::size_t at = 0; at < profile.id.size(); ++at) {
        char digits[3];
        std::snprintf(digits, sizeof(digits), "%02x", profile.id[at]);
        name += at == 4 || at == 6 || at == 8 || at == 10 ? "-" : "";
        name += digits;
    }
    return (std::filesystem::path(file).parent_path() / (name + end)).string();
}

// The pictures a profile can have: 0 is the default (its player's character: no file of its own), then
// every character of the app's folder (<folder>/<name>/profile.jpg: the default one, then the others
// in the order of their names), then,
// where there is one, the profile's own from elsewhere (a game or another emulator wrote it), which is
// kept beside the others while another is chosen.
struct Pictures {
    std::vector<std::string> files;  // as they can be shown
    int chosen = 0;
    bool own = false;                // the last one is the profile's own
};
inline std::string FolderOfCharacter(const std::string& folder, std::string_view id) {
    return folder + "/" + std::string(id) + "/profile.jpg";
}
inline std::vector<std::string> CharacterIds(const std::string& folder) {
    std::vector<std::string> ids;
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        const std::string id = it->path().filename().string();
        std::error_code ignored;
        if (std::filesystem::is_regular_file(FolderOfCharacter(folder, id), ignored)) ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    std::stable_partition(ids.begin(), ids.end(), [](const std::string& id) { return id == "vesper"; });
    return ids;
}
// A character's picture can be drawn anew. The profiles that chose it have a copy of the old one, which would then pass
// for a picture from elsewhere: <folder>/<name>/replaced.txt lists the old ones (FNV-1a, 64 bits, one to a line).
inline bool Replaced(const std::string& folder, std::string_view id, std::string_view picture) {
    std::ifstream list(folder + "/" + std::string(id) + "/replaced.txt");
    std::uint64_t hash = 0xcbf29ce484222325;
    for (const char c : picture) hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3;
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    for (std::string line; list >> line;)
        if (line == text) return true;
    return false;
}
inline Pictures LoadPictures(const Profile& profile, const std::string& folder, const std::string& file = File(),
                             const std::string& settings = SettingsFile()) {
    Pictures pictures;
    std::error_code error;
    const std::vector<std::string> ids = CharacterIds(folder);
    const std::string character = LoadCharacter(profile.Key(), settings).id;
    const bool known = std::find(ids.begin(), ids.end(), character) != ids.end();
    pictures.files.push_back(FolderOfCharacter(folder, known ? character : "vesper"));
    for (const std::string& id : ids) pictures.files.push_back(FolderOfCharacter(folder, id));
    const std::string mine = PictureFile(profile, file), kept = PictureFile(profile, file, "-own.jpg");
    std::string bytes, other;
    if (Settings::ReadFile(mine, bytes)) {
        for (std::size_t index = 1; index < pictures.files.size() && pictures.chosen == 0; ++index)
            if (Settings::ReadFile(pictures.files[index], other) && other == bytes) pictures.chosen = static_cast<int>(index);
        for (std::size_t index = 0; index < ids.size() && pictures.chosen == 0; ++index)
            if (Replaced(folder, ids[index], bytes) && Settings::ReadFile(pictures.files[index + 1], other) &&
                Settings::WriteFile(mine, other)) // (games read this file)
                pictures.chosen = static_cast<int>(index) + 1;
        pictures.own = pictures.chosen == 0;
    }
    if (pictures.own) {
        pictures.chosen = static_cast<int>(pictures.files.size());
        pictures.files.push_back(mine);
    } else if (std::filesystem::is_regular_file(kept, error)) {
        pictures.own = true;
        pictures.files.push_back(kept);
    }
    return pictures;
}
inline std::string ShownPicture(const Profile& profile, const std::string& folder) {
    const Pictures pictures = LoadPictures(profile, folder);
    return pictures.files[static_cast<std::size_t>(pictures.chosen)];
}
inline bool ChoosePicture(const Profile& profile, int choice, const std::string& folder, const std::string& file = File(),
                          const std::string& settings = SettingsFile()) {
    const Pictures now = LoadPictures(profile, folder, file, settings);
    const int count = static_cast<int>(now.files.size());
    if (choice < 0 || choice >= count) return false;
    if (choice == now.chosen) return true;
    const std::string mine = PictureFile(profile, file), kept = PictureFile(profile, file, "-own.jpg");
    if (now.own && now.chosen == count - 1 && std::rename(mine.c_str(), kept.c_str()) != 0) return false;
    if (choice == 0) {
        std::error_code error;
        std::filesystem::remove(mine, error);
        return !error;
    }
    if (now.own && choice == count - 1) return std::rename(kept.c_str(), mine.c_str()) == 0;
    std::string bytes;
    // (whole, by way of a file beside it)
    return Settings::ReadFile(now.files[static_cast<std::size_t>(choice)], bytes) && !bytes.empty() &&
           Settings::WriteFile(mine, bytes);
}

// The character a profile shows, by its folder: the one whose picture was chosen, else its player's own choice,
// else the default one (also while the picture is from elsewhere).
inline std::string ShownCharacter(const Profile& profile, const std::string& folder, const std::string& file = File(),
                                  const std::string& settings = SettingsFile()) {
    const std::vector<std::string> ids = CharacterIds(folder);
    const Pictures pictures = LoadPictures(profile, folder, file, settings);
    if (pictures.chosen >= 1 && pictures.chosen <= static_cast<int>(ids.size()))
        return ids[static_cast<std::size_t>(pictures.chosen - 1)];
    const std::string id = LoadCharacter(profile.Key(), settings).id;
    return std::find(ids.begin(), ids.end(), id) != ids.end() ? id : "vesper";
}

// Its settings go with a profile that is taken off the list (its save data stays).
inline bool Forget(const Profile& profile, const std::string& settings = SettingsFile()) {
    Settings::Json whole = Settings::LoadWhole(settings);
    const Settings::Json before = whole;
    for (const char* place : {"/profile_settings", "/profiles/not_in_games"})
        if (const Settings::Json::json_pointer at(place); whole.contains(at) && whole.at(at).is_object())
            whole.at(at).erase(profile.Key());
    return whole == before || Settings::WriteWhole(whole, settings);
}

// The chosen profile's place in Eden's list (Settings::values.current_user), for a game start.
inline int CurrentIndex(const std::string& file = File(), const std::string& settings = SettingsFile()) {
    const std::vector<Profile> profiles = Read(file);
    return std::max(0, IndexOf(profiles, SettingsValue(Settings::LoadWhole(settings), "/profiles/current")));
}
} // namespace Eden::Profiles
