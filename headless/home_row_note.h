// Tengu - The games of the library as they were last read, for Home's row: the launcher shows them all at once when it
// opens, and reads the files behind it. A line a game: "<title ID>\t<file>\t<name>\t<cover>".
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::HomeRowNote {

struct Game {
    std::uint64_t title_id = 0;
    std::string file, name, cover;
};

inline constexpr std::size_t kMost = 400; // games
inline constexpr std::size_t kLargest = 1u << 20;

inline bool Plain(std::string_view text) { return text.find_first_of("\t\r\n") == std::string_view::npos; }

inline std::string Text(const std::vector<Game>& games) {
    std::string text;
    std::size_t count = 0;
    for (const Game& game : games) {
        if (game.file.empty() || !Plain(game.file) || !Plain(game.name) || !Plain(game.cover)) continue;
        if (++count > kMost) break;
        char id[17];
        std::snprintf(id, sizeof(id), "%016llX", static_cast<unsigned long long>(game.title_id));
        text += std::string(id) + '\t' + game.file + '\t' + game.name + '\t' + game.cover + '\n';
    }
    return text;
}

inline std::vector<Game> Parse(std::string_view text) {
    std::vector<Game> games;
    while (!text.empty() && games.size() < kMost) {
        const std::size_t end = text.find('\n');
        if (end == std::string_view::npos) break; // (a line cut off)
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end + 1);
        std::string_view part[4];
        int parts = 0;
        for (; parts < 3; ++parts) {
            const std::size_t tab = line.find('\t');
            if (tab == std::string_view::npos) break;
            part[parts] = line.substr(0, tab);
            line.remove_prefix(tab + 1);
        }
        part[3] = line;
        if (parts != 3 || part[0].size() != 16 || part[1].empty() || !Plain(line)) continue;
        Game game;
        bool good = true;
        for (const char c : part[0]) {
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            good &= digit >= 0;
            game.title_id = game.title_id << 4 | static_cast<std::uint64_t>(digit & 15);
        }
        if (!good) continue;
        game.file = part[1];
        game.name = part[2];
        game.cover = part[3];
        games.push_back(std::move(game));
    }
    return games;
}

inline std::vector<Game> Load(const std::string& path) {
    std::string text;
    if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
        char buffer[4096];
        for (std::size_t got; text.size() < kLargest && (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0;) text.append(buffer, got);
        std::fclose(file);
    }
    return Parse(text);
}

// Written beside it and renamed; not at all when it says the same already.
inline bool Save(const std::string& path, const std::vector<Game>& games) {
    const std::string text = Text(games);
    if (text == Text(Load(path))) return true;
    const std::string staged = path + ".new";
    std::FILE* file = std::fopen(staged.c_str(), "wb");
    if (!file) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (std::fclose(file) != 0 || !ok || std::rename(staged.c_str(), path.c_str()) != 0) {
        (void)std::remove(staged.c_str());
        return false;
    }
    return true;
}

} // namespace Eden::HomeRowNote
