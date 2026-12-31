// SPDX-License-Identifier: GPL-3.0-or-later
// (EglantinePS5) The environment as it stood before the first game (env.txt applied), put back
// before each next one. A game's start sets its own defaults with setenv (an adventure game's memory and
// renderer switches, the indirect-branch cache...); with games run one after another in one
// process (fresh starts off) they stayed for the next game. EDEN_SESSION_ENV_RESTORE=0: as before.
#pragma once
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

extern char** environ;

namespace Eden::EnvSnapshot {
inline std::map<std::string, std::string> Read() {
    std::map<std::string, std::string> values;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        const char* equals = std::strchr(*entry, '=');
        if (equals == nullptr) continue;
        values.emplace(std::string(*entry, static_cast<std::size_t>(equals - *entry)), std::string(equals + 1));
    }
    return values;
}

inline std::map<std::string, std::string>& Saved() {
    static std::map<std::string, std::string> saved;
    return saved;
}

inline void Take() { Saved() = Read(); }

// Returns how many variables were taken away or set back.
inline std::size_t Restore() {
    const char* on = std::getenv("EDEN_SESSION_ENV_RESTORE");
    if (on != nullptr && on[0] == '0') return 0;
    const auto& saved = Saved();
    if (saved.empty()) return 0;
    const auto now = Read();
    std::size_t changed = 0;
    for (const auto& [name, value] : now) {
        const auto it = saved.find(name);
        if (it == saved.end()) {
            unsetenv(name.c_str());
            ++changed;
        } else if (it->second != value) {
            setenv(name.c_str(), it->second.c_str(), 1);
            ++changed;
        }
    }
    for (const auto& [name, value] : saved)
        if (now.find(name) == now.end()) {
            setenv(name.c_str(), value.c_str(), 1);
            ++changed;
        }
    return changed;
}
} // namespace Eden::EnvSnapshot
