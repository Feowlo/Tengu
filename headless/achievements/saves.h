// SPDX-License-Identifier: GPL-3.0-or-later
// The saves whose achievements are kept: a title has one state file for the usual save and one for each version of it with
// a save of its own (game_versions.h). For the launcher: which there are, and reading those that changed.
#pragma once
#include "achievements.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Eden::Achievements {

struct SaveState {
    std::uint64_t title = 0;
    std::string suffix; // as in Start; empty: the usual save
    std::int64_t played = 0; // when it was played last
};

// A state file's name: "<16 hex digits>.json", or with ".version-<key>" before the end. False: another file.
inline bool ParseStateName(std::string_view name, SaveState& out) {
    constexpr std::string_view kEnd = ".json", kVersion = ".version-";
    if (name.size() < 16 + kEnd.size() || name.substr(name.size() - kEnd.size()) != kEnd) return false;
    const std::string digits{name.substr(0, 16)};
    const std::string_view suffix = name.substr(16, name.size() - 16 - kEnd.size());
    if (digits.find_first_not_of("0123456789ABCDEFabcdef") != std::string::npos) return false;
    if (!suffix.empty() && (suffix.size() <= kVersion.size() || suffix.substr(0, kVersion.size()) != kVersion ||
                            !std::all_of(suffix.begin() + kVersion.size(), suffix.end(),
                                         [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; })))
        return false;
    out.title = std::strtoull(digits.c_str(), nullptr, 16);
    out.suffix = suffix;
    return out.title != 0;
}

// Unix time of the last session: at the beginning of the file (state_file.h). 0: it does not say.
inline std::int64_t LastPlayed(const std::string& file) {
    char head[2048];
    std::FILE* const in = std::fopen(file.c_str(), "rb");
    if (!in) return 0;
    const std::string_view text(head, std::fread(head, 1, sizeof(head) - 1, in));
    std::fclose(in);
    const std::size_t play = text.find("\"play\""), at = play == std::string_view::npos ? play : text.find("\"last\"", play);
    if (at == std::string_view::npos) return 0;
    const std::string number{text.substr(std::min(at + 6, text.size()), 32)};
    return std::strtoll(number.c_str() + std::min(number.find_first_of("0123456789"), number.size()), nullptr, 10);
}

// Those of a user, the last played first.
inline std::vector<SaveState> SaveStates(const std::string& state, const std::string& user) {
    std::vector<SaveState> found;
    const std::string folder = state + "/users/" + user;
    DIR* const dir = user.empty() ? nullptr : ::opendir(folder.c_str());
    if (!dir) return found;
    while (const dirent* const entry = ::readdir(dir)) {
        SaveState save;
        if (!ParseStateName(entry->d_name, save)) continue;
        save.played = LastPlayed(folder + "/" + entry->d_name);
        found.push_back(std::move(save));
    }
    ::closedir(dir);
    std::sort(found.begin(), found.end(), [](const SaveState& a, const SaveState& b) {
        return a.played != b.played ? a.played > b.played : std::pair(a.title, a.suffix) < std::pair(b.title, b.suffix);
    });
    return found;
}

inline std::vector<std::string> Users(const std::string& state) {
    std::vector<std::string> users;
    if (DIR* const dir = ::opendir((state + "/users").c_str())) {
        while (const dirent* const entry = ::readdir(dir))
            if (const std::string_view name{entry->d_name}; name.size() == 32) users.emplace_back(name);
        ::closedir(dir);
    }
    return users;
}
// The games somebody has a record of.
inline std::set<std::uint64_t> RecordedTitles(const std::string& state) {
    std::set<std::uint64_t> titles;
    for (const std::string& user : Users(state))
        for (const SaveState& save : SaveStates(state, user)) titles.insert(save.title);
    return titles;
}

// LookAway at each save of each user whose achievements are kept, and at the own saves that versions of these games have.
// versions(title): their suffixes. changed(): after each state that was written. How many were.
inline int LookAwayAtAll(const Places& places, const std::string& save_root, const std::string& app_version,
                         const std::function<std::vector<std::string>(std::uint64_t)>& versions, const std::atomic<bool>& stop,
                         const std::function<void()>& changed) {
    int count = 0;
    for (const std::string& user : Users(places.state)) {
        const std::vector<SaveState> states = SaveStates(places.state, user);
        std::set<std::uint64_t> titles;
        std::set<std::pair<std::uint64_t, std::string>> seen;
        const auto look = [&](std::uint64_t title, const std::string& suffix) {
            if (stop.load() || !seen.emplace(title, suffix).second) return;
            Start start;
            start.places = places;
            start.user = user;
            start.title = title;
            start.save_root = save_root;
            start.save_suffix = suffix;
            start.app_version = app_version;
            if (LookAway(std::move(start), &stop)) ++count, changed();
        };
        for (const SaveState& state : states) {
            if (titles.insert(state.title).second)
                for (const std::string& suffix : versions(state.title))
                    if (!suffix.empty()) look(state.title, suffix);
            look(state.title, state.suffix);
        }
    }
    return count;
}

} // namespace Eden::Achievements
