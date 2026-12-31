// SPDX-License-Identifier: GPL-3.0-or-later
// Cheat files in a game's mods: which of their cheats are for a version of the game, and whether too
// many are on. They are the player's own; mods/<title ID>/<name>/cheats/<build ID>.txt. Earlier versions
// of the app downloaded some, in a mod named cheats.h kDatabaseMod with a source.txt: these go on working.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "cheats.h"
#include "mods.h"
#include "patch_library.h"

namespace Eden::CheatFiles {
namespace fs = std::filesystem;

inline constexpr std::size_t kMaxFile = 2u << 20; // the largest file there is under 1 MB
inline constexpr std::size_t kMaxName = 60;      // bytes: as far as cheats.h Key compares
inline constexpr const char* kMarker = "source.txt";

inline bool IsBuildId(std::string_view text) {
    return text.size() == 16 && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}
inline std::string Upper(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

// At most `size` bytes of UTF-8, cut between characters.
inline std::string Cut(std::string text, std::size_t size) {
    if (text.size() > size) {
        while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;
        text.resize(size);
    }
    return Patches::Trim(text);
}

// A cheat's name as it can stand between its brackets and on the screen.
inline std::string CleanName(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) out += ' ';
        else if (c == '[' || c == '{') out += '(';
        else if (c == ']' || c == '}') out += ')';
        else out += c;
    }
    return Cut(Patches::Trim(out), kMaxName);
}

// A code line as written back: its words, each of 8 hex digits, one blank apart. False when the
// line is anything else.
inline bool CodeLine(std::string_view line, std::string& out, std::size_t& words) {
    std::size_t at = 0;
    bool first = true;
    while (at < line.size()) {
        if (std::isspace(static_cast<unsigned char>(line[at]))) {
            ++at;
            continue;
        }
        std::size_t end = at;
        while (end < line.size() && std::isxdigit(static_cast<unsigned char>(line[end]))) ++end;
        if (end - at != 8 || (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end])))) return false;
        if (!first) out += ' ';
        out += Upper(line.substr(at, 8));
        first = false;
        ++words;
        at = end;
    }
    out += '\n';
    return true;
}

struct Section {
    std::string name;
    std::string code;
    std::size_t words = 0;
    bool master = false;
    bool bad = false;
};

// The sections of a cheat file: "[name]" (or "{name}", the master code) and code lines.
inline std::vector<Section> Sections(std::string_view key, std::string_view text) {
    std::vector<Section> sections;
    if (key.size() >= 2 && ((key.front() == '[' && key.back() == ']') || (key.front() == '{' && key.back() == '}')))
        key = key.substr(1, key.size() - 2);
    Section current;
    current.name = CleanName(key);
    const auto finish = [&] {
        if (current.words != 0 || (current.bad && current.master)) sections.push_back(current);
    };
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        const std::string line = Patches::Trim(text.substr(start, end - start));
        start = end + 1;
        if (line.empty()) continue;
        const bool square = line.size() >= 2 && line.front() == '[' && line.back() == ']';
        const bool brace = line.size() >= 2 && line.front() == '{' && line.back() == '}';
        if (square || brace) {
            finish();
            current = {};
            current.master = brace;
            current.name = CleanName(std::string_view(line).substr(1, line.size() - 2));
        } else if (!current.bad && !CodeLine(line, current.code, current.words)) {
            current.bad = true;
        }
    }
    finish();
    return sections;
}

// The name of a build's cheat file: the first 16 of its ID's hex digits.
inline std::string FileId(const std::string& build_id) { return Upper(std::string_view{build_id}.substr(0, 16)); }

inline std::string ReadText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    std::string text(kMaxFile + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}
// Whether a mod's folder is one the app downloaded.
inline bool Ours(const std::string& mod_folder) {
    std::error_code error;
    return fs::is_regular_file(fs::path(mod_folder) / kMarker, error);
}

// The names of the cheats in the mod's files for a version of the game: build_ids as the
// launcher knows them (content_compat.h: 64 hex digits, of which a cheat file has the first 16).
inline std::set<std::string> NamesFor(const std::string& mod_folder, const std::vector<std::string>& build_ids) {
    std::set<std::string> names;
    for (const auto& file : Mods::ListFolder(fs::path(mod_folder) / "cheats")) {
        const std::string stem = Upper(file.path().stem().string());
        if (Mods::IsFolder(file) || Mods::Lower(file.path().extension().string()) != ".txt" || !IsBuildId(stem) ||
            std::none_of(build_ids.begin(), build_ids.end(),
                         [&](const std::string& id) { return Upper(std::string_view(id).substr(0, 16)) == stem; }))
            continue;
        for (const Patches::Entry& entry : Patches::ParseCheats(ReadText(file.path()), {}))
            names.insert(Eden::Cheats::Key({}, entry.name));
    }
    return names;
}

// Eden runs all the cheats that are on as one program of at most this many code words
// (DmntCheatVm::MaximumProgramOpcodeCount); with more, none of them runs.
inline constexpr std::size_t kMostWordsOn = 0x400;

// Whether the cheats that are on come to more than that for the game about to start: the mods'
// cheat files for its build (build_ids; not known: the build with the most), master codes with them.
inline bool TooManyOn(const std::vector<Mods::Mod>& mods, const std::vector<std::string>& disabled,
                      const std::vector<std::string>& chosen, const std::vector<std::string>& build_ids) {
    std::map<std::string, std::size_t> words; // by build; "": the loose files, which run with any
    for (const Mods::Mod& mod : mods) {
        if (std::find(disabled.begin(), disabled.end(), mod.name) != disabled.end()) continue;
        std::vector<std::pair<std::string, fs::path>> files;
        if (mod.layout == Mods::Layout::cheat_file) {
            files.emplace_back("", mod.folder);
        } else if (!mod.folder.empty()) {
            for (const auto& file : Mods::ListFolder(Mods::Child(mod.folder, "cheats"))) {
                const std::string stem = Upper(file.path().stem().string());
                if (!Mods::IsFolder(file) && Mods::Lower(file.path().extension().string()) == ".txt" && IsBuildId(stem) &&
                    (build_ids.empty() || std::any_of(build_ids.begin(), build_ids.end(), [&](const std::string& id) {
                         return Upper(std::string_view(id).substr(0, 16)) == stem;
                     })))
                    files.emplace_back(stem, file.path());
            }
        }
        const bool database = mod.name == Eden::Cheats::kDatabaseMod;
        for (const auto& [stem, file] : files) {
            std::size_t master = 0, others = 0;
            bool any = false;
            for (const Section& section : Sections({}, ReadText(file))) {
                if (section.bad) continue;
                if (section.master) {
                    master += section.words;
                    continue;
                }
                bool runs = mod.cheats.empty() && !database; // a single cheat runs with its mod
                for (const Patches::Entry& entry : mod.cheats)
                    if (Eden::Cheats::Key(mod.name, entry.name) == Eden::Cheats::Key(mod.name, section.name)) {
                        runs = std::find(chosen.begin(), chosen.end(), entry.id) != chosen.end();
                        break;
                    }
                if (runs) {
                    others += section.words;
                    any = true;
                }
            }
            words[stem] += others + (!database || any ? master : 0);
        }
    }
    const std::size_t loose = words[""];
    std::size_t most = loose;
    for (const auto& [stem, count] : words)
        if (!stem.empty()) most = std::max(most, count + loose);
    return most > kMostWordsOn;
}
} // namespace Eden::CheatFiles
