// SPDX-License-Identifier: GPL-3.0-or-later
// The achievement lists that are somebody else's, fetched on the player's console from the public repositories they come from, each
// at a fixed commit and only when it is byte for byte the file we know (tools/make-list-sources.py makes the table of them).
// Only for games the player has, by headless/eglantineps5/achievement_reading.cpp. No drawing and no libcurl in here;
// headless/list_sources_check.cpp has a made-up repository.
//
// <state>/fetched/<folder>/<file>, and <folder>/LICENSE beside them (places.h names the folders). A file is checked before it is written, and
// one that is there and right is never asked for again.
#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "market_work.h"
#include "sharing.h"

namespace Eden::Achievements::ListSources {

using Market::HexOf;
using Market::Sha256;

// The app is shipped without these lists. False: nothing is asked, and those that are there stay in use.
inline constexpr bool kFetchLists = true;

inline constexpr std::size_t kMostList = 1u << 20;
inline constexpr int kAtOnce = 20; // files in one go, a little more to finish a game: the rest a while later

struct Source {
    std::string name, repository, commit, licence, folder; // for the player to see whose work it is
    std::string files, licence_url, licence_sha256;
    std::map<std::string, std::pair<std::string, std::string>> lists; // title ID: file, SHA-256
};
inline bool FileName(const std::string& name) {
    return !name.empty() && name.size() <= 40 && name[0] != '.' && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}
// Empty: the table is not one.
inline std::vector<Source> ReadSources(const std::string& text) {
    std::vector<Source> out;
    try {
        const auto root = nlohmann::json::parse(text);
        for (const auto& one : root.at("sources")) {
            Source s{one.at("name"), one.at("repository"), one.at("commit"), one.at("licence"), one.at("folder"), one.at("files"), one.at("licence_file").at(0), one.at("licence_file").at(1), {}};
            for (const auto& [title, file] : one.at("lists").items()) s.lists[title] = {file.at(0).get<std::string>(), file.at(1).get<std::string>()};
            const bool sound = FileName(s.folder) && s.files.starts_with("https://") && s.licence_url.starts_with("https://") && s.commit.size() == 40 &&
                               std::all_of(s.lists.begin(), s.lists.end(), [](const auto& l) { return Sharing::IsHex16(l.first) && FileName(l.second.first); });
            if (!sound) return {};
            out.push_back(std::move(s));
        }
    } catch (const nlohmann::json::exception&) {
        return {};
    }
    return out;
}

inline bool Here(const std::string& file) {
    struct stat info{};
    return ::stat(file.c_str(), &info) == 0;
}
// It is the one the table has: after an update of the app that may be a newer one, and then it is fetched again.
inline bool Right(const std::string& file, const std::string& sha256) { return Here(file) && HexOf(Sha256(Sharing::ReadUpTo(file, kMostList))) == sha256; }

// titles: base IDs of the player's games. Those with a list in the table that is not here yet.
inline std::set<std::string> Missing(const std::string& state, const std::vector<Source>& sources, const std::vector<std::string>& titles) {
    std::set<std::string> out;
    for (const std::string& title : titles)
        for (const Source& s : sources)
            if (const auto list = s.lists.find(title); list != s.lists.end() && !Here(state + "/fetched/" + s.folder + "/" + list->second.first)) out.insert(title);
    return out;
}

struct Fetched {
    int files = 0;
    bool cut_off = false; // offline, stopped, or the host has had enough of us: another time
    std::string said;     // for the log
};
// ask: a GET, https only. A game's lists come together (one leaves out what another has), so they go game by game.
inline Fetched Fetch(const std::string& state, const std::vector<Source>& sources, const std::vector<std::string>& titles, const std::function<bool()>& go_on,
                     const std::function<Sharing::Answer(const std::string& url)>& ask) {
    Fetched out;
    (void)::mkdir(state.c_str(), 0777);
    (void)::mkdir((state + "/fetched").c_str(), 0777);
    std::set<std::string> checked;
    // True: the file is there.
    const auto get = [&](const Source& s, const std::string& url, const std::string& name, const std::string& sha256) {
        const std::string folder = state + "/fetched/" + s.folder + "/";
        if (checked.contains(folder + name) || Right(folder + name, sha256)) return checked.insert(folder + name), true;
        out.cut_off = out.cut_off || !go_on();
        if (out.cut_off) return false;
        const Sharing::Answer answer = ask(url);
        if (answer.status != 200) {
            out.said += s.name + ": HTTP " + std::to_string(answer.status) + "; ";
            out.cut_off = answer.status != 404;
            return false;
        }
        if (answer.body.size() > kMostList || HexOf(Sha256(answer.body)) != sha256) return out.said += name + " is not the file we know; ", false;
        (void)::mkdir(folder.c_str(), 0777);
        if (!PlayTime::WriteWhole(folder + name, answer.body)) return out.said += "it could not be written; ", out.cut_off = true, false;
        return ++out.files, true;
    };
    for (const std::string& title : titles) {
        if (out.cut_off || out.files >= kAtOnce) break;
        for (const Source& s : sources)
            // (its licence goes with it, and comes first)
            if (const auto list = s.lists.find(title); list != s.lists.end() && get(s, s.licence_url, "LICENSE", s.licence_sha256))
                (void)get(s, s.files + list->second.first, list->second.first, list->second.second);
    }
    if (out.files) out.said += std::to_string(out.files) + " files came";
    return out;
}

} // namespace Eden::Achievements::ListSources
