// SPDX-License-Identifier: GPL-3.0-or-later
// Cheats chosen one by one. Eden runs every cheat of every mod that is on; a mod that lists
// several (mods.h) has each of them chosen in the launcher instead (Library > Game settings >
// Mods), and the ones not chosen are named here before the game starts. The derived
// patch_manager.cpp (headless/CMakeLists.txt) passes each mod's cheat list through Append(),
// which leaves those in the list but switched off: Eden's cheat machine skips them.
#pragma once
#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::Cheats {
// The mod the launcher's downloaded cheats are kept in (cheats_files.h). Its cheats are the other
// way round from the rest: one runs only when it was chosen, however many the file holds, and its
// master code only with one of them.
inline constexpr std::string_view kDatabaseMod = "switch-cheats-db";

// A cheat as both sides name it: its mod, then its own name without the blanks around it. Eden
// keeps the first 63 bytes of a name, so no more than that is compared.
inline std::string Key(std::string_view mod, std::string_view cheat) {
    while (!cheat.empty() && std::isspace(static_cast<unsigned char>(cheat.front()))) cheat.remove_prefix(1);
    while (!cheat.empty() && std::isspace(static_cast<unsigned char>(cheat.back()))) cheat.remove_suffix(1);
    cheat = cheat.substr(0, 60);
    while (!cheat.empty() && std::isspace(static_cast<unsigned char>(cheat.back()))) cheat.remove_suffix(1);
    return std::string(mod) + "#" + std::string(cheat);
}

// The cheats that stay off in the game about to start (main.cpp fills it before Eden boots).
inline std::vector<std::string>& Off() {
    static std::vector<std::string> off;
    return off;
}

// The downloaded cheats chosen for the game about to start, as Key() names them (main.cpp).
inline std::vector<std::string>& DatabaseOn() {
    static std::vector<std::string> on;
    return on;
}

inline std::atomic<bool>& AnyOnStore() {
    static std::atomic<bool> any{false};
    return any;
}
// Whether any cheat code is switched on in this run: true once the game's cheat list, as Eden
// loaded it, holds one that runs. Unlocks made while it is true are not to count.
inline bool AnyOn() {
    return AnyOnStore().load();
}

inline bool Runs(std::string_view mod, std::string_view cheat) {
    if (mod == kDatabaseMod) {
        const auto& on = DatabaseOn();
        return std::find(on.begin(), on.end(), Key(mod, cheat)) != on.end();
    }
    const auto& off = Off();
    return std::find(off.begin(), off.end(), Key(mod, cheat)) == off.end();
}

// A mod's cheat list as Eden parsed it, added to the game's: the first entry is the file's
// master code, which always stays.
template <typename Entries>
void Append(Entries& out, const Entries& list, std::string_view mod) {
    bool chosen = mod != kDatabaseMod; // a downloaded file's master code waits for one of its cheats
    for (const auto& entry : list)
        chosen |= entry.cheat_id != 0 && entry.enabled && Runs(mod, entry.definition.readable_name.data());
    for (auto entry : list) {
        if (entry.cheat_id != 0 && entry.enabled) entry.enabled = Runs(mod, entry.definition.readable_name.data());
        if (entry.cheat_id == 0 && !chosen) entry.enabled = false;
        if (entry.enabled && entry.definition.num_opcodes != 0) AnyOnStore() = true;
        out.push_back(entry);
    }
}
} // namespace Eden::Cheats
