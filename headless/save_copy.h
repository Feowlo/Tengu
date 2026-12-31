// SPDX-License-Identifier: GPL-3.0-or-later
// The saves of another emulator's folder, copied once (the setup guide's folder step).
//
// EglantinePS5 and ProsperoEden keep their data in the same layout as this app: <folder>/user/nand holds the saves
// (user/save/0000000000000000/<profile>/<title>) and the profiles they belong to (system/save/8000000000000010), and
// <folder>/config/<name>.json says which PS5 user plays as which profile. All three are taken together, so that
// everybody finds their own saves. Only read there: that emulator goes on as before, and the two are apart from then on.
//
// Mariachii (github.com/mihawk-99/PS5_Mariachii, ui/save_store.cpp) has a layout of its own: <folder>/save/<title> for its
// first player and <folder>/profiles/<number>/save/<title> for the others. Its first player's saves go to the profile in
// use, each other player gets a new profile.
//
// The guide writes the folder down (Ask); the next start copies, before anything of the emulator is open (Run). Never
// over saves: with one of its own in place nothing is copied. A copy that fails half-way leaves nothing behind.
#pragma once
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "profiles.h"
#include "settings_store.h"

namespace Eden::SaveCopy {
namespace fs = std::filesystem;

inline constexpr const char* kSaves = "nand/user/save";
inline constexpr const char* kProfiles = "nand/system/save/8000000000000010";

// Whether there is any file under `folder`.
inline bool HoldsFiles(const fs::path& folder) {
    std::error_code files;
    for (fs::recursive_directory_iterator at{folder, files}, last; !files && at != last; at.increment(files)) {
        std::error_code kind;
        if (at->is_regular_file(kind)) return true;
    }
    return false;
}
inline bool IsTitle(const std::string& name) {
    return name.size() == 16 && name.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos;
}

// How many games have saves in a data folder's user folder: titles with a file in them, whoever's they are.
inline int Games(const fs::path& user) {
    std::vector<std::string> titles;
    std::error_code error;
    for (fs::directory_iterator space{user / kSaves, error}, end; !error && space != end; space.increment(error)) {
        std::error_code inner;
        for (fs::directory_iterator player{space->path(), inner}; !inner && player != end; player.increment(inner)) {
            std::error_code deeper;
            for (fs::directory_iterator title{player->path(), deeper}; !deeper && title != end; title.increment(deeper)) {
                const std::string name = title->path().filename().string();
                if (HoldsFiles(title->path()) && std::find(titles.begin(), titles.end(), name) == titles.end()) titles.push_back(name);
            }
        }
    }
    return static_cast<int>(titles.size());
}

// Mariachii's players that have saves: each one's save folder, the first player's first.
inline std::vector<fs::path> MariachiiPlayers(const fs::path& folder) {
    std::vector<fs::path> found;
    const auto take = [&found](const fs::path& save) {
        std::error_code error;
        for (fs::directory_iterator title{save, error}, end; !error && title != end; title.increment(error))
            if (IsTitle(title->path().filename().string()) && HoldsFiles(title->path())) {
                found.push_back(save);
                return true;
            }
        return false;
    };
    (void)take(folder / "save");
    std::vector<std::pair<int, fs::path>> others;
    std::error_code error;
    for (fs::directory_iterator at{folder / "profiles", error}, end; !error && at != end; at.increment(error)) {
        const std::string name = at->path().filename().string();
        if (!name.empty() && name.size() < 6 && name.find_first_not_of("0123456789") == std::string::npos)
            others.emplace_back(std::stoi(name), at->path() / "save");
    }
    std::sort(others.begin(), others.end());
    for (const auto& [number, save] : others) (void)take(save);
    return found;
}

// How many games have saves in another emulator's folder, whichever layout it has.
inline int GamesIn(const fs::path& folder) {
    if (const int games = Games(folder / "user"); games != 0) return games;
    std::vector<std::string> titles;
    for (const fs::path& save : MariachiiPlayers(folder)) {
        std::error_code error;
        for (fs::directory_iterator title{save, error}, end; !error && title != end; title.increment(error)) {
            const std::string name = title->path().filename().string();
            if (IsTitle(name) && HoldsFiles(title->path()) && std::find(titles.begin(), titles.end(), name) == titles.end())
                titles.push_back(name);
        }
    }
    return static_cast<int>(titles.size());
}

inline bool Ask(const std::string& request, const std::string& folder) {
    std::ofstream out(request, std::ios::binary | std::ios::trunc);
    out << folder << '\n';
    out.close();
    return !out.fail();
}
inline void Forget(const std::string& request) {
    std::error_code error;
    fs::remove(request, error);
}
inline std::string Asked(const std::string& request) {
    std::string folder;
    std::ifstream in(request, std::ios::binary);
    std::getline(in, folder);
    while (!folder.empty() && (folder.back() == '\r' || folder.back() == '/')) folder.pop_back();
    return folder;
}

// The settings file of the emulator whose folder it is: the one in config/ that knows profiles.
inline Settings::Json ProfilesOf(const fs::path& folder) {
    std::error_code error;
    for (fs::directory_iterator at{folder / "config", error}, end; !error && at != end; at.increment(error)) {
        std::error_code kind;
        if (at->path().extension() != ".json" || !at->is_regular_file(kind)) continue;
        std::ifstream in(at->path(), std::ios::binary);
        const Settings::Json whole = Settings::Json::parse(in, nullptr, false);
        if (whole.is_object() && whole.contains("profiles") && whole["profiles"].is_object()) return whole["profiles"];
    }
    return nullptr;
}

struct Result {
    int games = 0;     // copied
    std::string error; // why nothing was; empty: it worked
};

inline Result CopyMariachii(const fs::path& from, const fs::path& user, const std::string& settings) {
    Result result;
    const std::vector<fs::path> players = MariachiiPlayers(from);
    if (players.empty()) return {0, "no saves there"};
    const std::string file = (user / kProfiles / "su/avators/profiles.dat").string();
    std::error_code error;
    fs::create_directories(fs::path{file}.parent_path(), error);
    Profiles::State state = Profiles::Resolve(-1, file, settings);
    if (state.profiles.empty()) return {0, "no profile could be written"};
    const fs::path beside = (user / kSaves).string() + ".copying";
    const auto fail = [&](const std::string& why) {
        std::error_code ignored;
        fs::remove_all(beside, ignored);
        return Result{0, why};
    };
    error.clear();
    fs::remove_all(beside, error);
    std::vector<std::string> keys{state.profiles[static_cast<std::size_t>(state.current)].Key()};
    bool more = false;
    // (Its first player may have no saves: who comes first here gets the profile in use all the same.)
    for (std::size_t i = 1; i < players.size() && state.profiles.size() < Profiles::kMax; ++i, more = true) {
        state.profiles.push_back(Profiles::Make(Profiles::FreeName(state.profiles)));
        keys.push_back(state.profiles.back().Key());
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const fs::path to = beside / "0000000000000000" / keys[i];
        error.clear();
        fs::create_directories(to, error);
        for (fs::directory_iterator title{players[i], error}, end; !error && title != end;) {
            const std::string name = title->path().filename().string();
            std::error_code copied;
            if (IsTitle(name) && HoldsFiles(title->path())) fs::copy(title->path(), to / name, fs::copy_options::recursive, copied);
            if (copied) return fail("copying failed: " + copied.message());
            title.increment(error);
        }
        if (error) return fail("copying failed: " + error.message());
    }
    const int games = GamesIn(from);
    if (more && !Profiles::Write(state.profiles, file)) return fail("the profiles could not be written");
    error.clear();
    fs::remove_all(user / kSaves, error);
    if (!error) fs::rename(beside, user / kSaves, error);
    if (error) return fail("putting them in place failed: " + error.message());
    result.games = games;
    return result;
}

inline Result Copy(const fs::path& from, const fs::path& user, const std::string& settings) {
    Result result;
    std::error_code error;
    if (fs::equivalent(from / "user", user, error)) return {0, "it is the folder in use"};
    if (Games(user) != 0) return {0, "there are saves already"};
    const int games = Games(from / "user");
    if (games == 0) return CopyMariachii(from, user, settings);
    const char* const parts[] = {kSaves, kProfiles};
    const auto beside = [&](const char* part) { return fs::path{(user / part).string() + ".copying"}; };
    const auto clean = [&] {
        for (const char* part : parts) {
            std::error_code ignored;
            fs::remove_all(beside(part), ignored);
        }
    };
    clean();
    for (const char* part : parts) {
        error.clear();
        if (!fs::is_directory(from / "user" / part, error)) continue;
        error.clear();
        fs::create_directories(beside(part).parent_path(), error);
        if (!error) fs::copy(from / "user" / part, beside(part), fs::copy_options::recursive, error);
        if (error) {
            result.error = "copying failed: " + error.message();
            clean();
            return result;
        }
    }
    // Whole, both of them: now they take their places. What was there holds no save (looked at above).
    for (const char* part : parts) {
        error.clear();
        if (!fs::is_directory(beside(part), error)) continue;
        error.clear();
        fs::remove_all(user / part, error);
        if (!error) fs::rename(beside(part), user / part, error);
        if (error) {
            result.error = "putting them in place failed: " + error.message();
            clean();
            return result;
        }
    }
    // Who plays as whom; without it the first PS5 user gets the first profile (profiles.h, Arrive).
    Settings::Json whole = Settings::LoadWhole(settings);
    if (!whole.is_object()) whole = Settings::Json::object();
    if (Settings::Json profiles = ProfilesOf(from); profiles.is_object()) whole["profiles"] = std::move(profiles);
    else whole.erase("profiles");
    (void)Settings::WriteWhole(whole, settings);
    result.games = games;
    return result;
}

// What was just set in the guide, for every player who came along: settings are each player's own
// (settings_store.h, ProfileAt), and the one who was set up is no longer the one who plays.
inline Settings::Json Personal(const Settings::Json& whole) {
    const std::string at = Settings::ProfileAt(whole);
    Settings::Json own = at.empty() ? whole : whole.value(Settings::Json::json_pointer(at), Settings::Json::object());
    if (!own.is_object()) return Settings::Json::object();
    for (const char* shared : Settings::kSharedKeys) own.erase(shared);
    return own;
}
inline void HandOn(const Settings::Json& own, const fs::path& user, const std::string& settings) {
    if (own.empty()) return;
    Settings::Json whole = Settings::LoadWhole(settings);
    std::set<std::string> keys;
    for (const auto& profile : Profiles::Read((user / kProfiles / "su/avators/profiles.dat").string())) keys.insert(profile.Key());
    if (const Settings::Json::json_pointer current("/profiles/current"); whole.contains(current) && whole.at(current).is_string())
        keys.insert(whole.at(current).get<std::string>());
    if (const Settings::Json::json_pointer users("/profiles/users"); whole.contains(users) && whole.at(users).is_object())
        for (const auto& key : whole.at(users))
            if (key.is_string()) keys.insert(key.get<std::string>());
    for (const std::string& key : keys)
        if (key.size() == 32 && !whole["profile_settings"].contains(key)) whole["profile_settings"][key] = own;
    for (const auto& [name, value] : own.items())
        if (!whole.contains(name)) whole[name] = value; // (the first player's place)
    (void)Settings::WriteWhole(whole, settings);
}

// At the start: what the guide asked for, once, whatever comes of it.
inline bool Run(const std::string& request, const fs::path& user, const std::string& settings, Result* result, std::string* folder) {
    *folder = Asked(request);
    if (folder->empty()) return false;
    Forget(request);
    const Settings::Json own = Personal(Settings::LoadWhole(settings));
    *result = Copy(*folder, user, settings);
    if (result->error.empty()) HandOn(own, user, settings);
    return true;
}
} // namespace Eden::SaveCopy
