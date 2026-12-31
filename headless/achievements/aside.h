// SPDX-License-Identifier: GPL-3.0-or-later
// The achievements a player has set aside: ones only noticed while the game runs, when the save came from elsewhere and
// is already past them. <state>/users/<user>/aside/<title>.txt, one ID a line (a version's own save: its
// suffix after the title, as in Start). One that is earned after all counts again.
#pragma once
#include "achievements.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>

#include <sys/stat.h>

namespace Eden::Achievements::Aside {

inline std::string File(const std::string& state, const std::string& user, std::uint64_t title, const std::string& save_suffix, bool make = false) {
    const std::string folder = state + "/users/" + user + "/aside";
    if (make) (void)::mkdir(folder.c_str(), 0777);
    char name[24];
    std::snprintf(name, sizeof(name), "/%016llX", static_cast<unsigned long long>(title & ~0xFFFull));
    return folder + name + save_suffix + ".txt";
}

inline std::set<std::string> Read(const std::string& state, const std::string& user, std::uint64_t title, const std::string& save_suffix) {
    std::set<std::string> ids;
    std::ifstream in(File(state, user, title, save_suffix));
    for (std::string line; ids.size() < 4096 && std::getline(in, line);)
        if (!line.empty()) ids.insert(line);
    return ids;
}

// False: it could not be written, and nothing changed.
inline bool Set(const std::string& state, const std::string& user, std::uint64_t title, const std::string& save_suffix, const std::string& id,
                bool aside) {
    if (id.empty() || id.find('\n') != std::string::npos) return false;
    std::set<std::string> ids = Read(state, user, title, save_suffix);
    if (aside) ids.insert(id);
    else ids.erase(id);
    const std::string file = File(state, user, title, save_suffix, true), fresh = file + ".new";
    {
        std::ofstream out(fresh, std::ios::trunc);
        for (const std::string& one : ids) out << one << '\n';
        if (!out.flush()) return false;
    }
    return std::rename(fresh.c_str(), file.c_str()) == 0;
}

// Marks them, and counts the list without them.
inline void Count(List& out, const std::set<std::string>& ids) {
    for (Item& item : out.items) {
        item.aside = !item.earned && ids.contains(item.id);
        if (item.aside) continue;
        Group& group = item.confirmed ? out.confirmed : out.unconfirmed;
        ++group.count;
        group.max_points += item.points;
        if (item.after_cheats) ++out.after_cheats;
        else if (item.earned) ++group.earned, group.points += item.points;
    }
    out.earned = out.confirmed.earned + out.unconfirmed.earned;
    out.points = out.confirmed.points + out.unconfirmed.points;
    out.max_points = out.confirmed.max_points + out.unconfirmed.max_points;
}

} // namespace Eden::Achievements::Aside
