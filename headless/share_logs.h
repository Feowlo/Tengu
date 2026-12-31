// SPDX-License-Identifier: GPL-3.0-or-later
// Settings > Diagnostics > Make a report to share: the last logs in one file, logs/report-to-share.txt, without what a
// public bug report should not say: names of games (the library's, and every game file's), title IDs, users, network
// addresses, hosts, mail addresses and long IDs (users, rights, a game's builds). Only a press on the row makes it.
//
// A title ID becomes <title 1>, <title 2>... in the order of the report, so that its lines can still be told apart. The play
// reports a game sends are left out whole. The crash report's own part keeps the long IDs: they are the app's build.
// What a game itself writes to a log is not known here: the row asks the player to look through the file.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Eden::ShareLogs {
namespace fs = std::filesystem;
inline constexpr const char* kFile = "report-to-share.txt";
// Of each log its beginning (what was started, and how) and its end (what went wrong).
inline constexpr std::size_t kHead = 256 * 1024, kTail = 2 * 1024 * 1024;

inline bool Word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || (static_cast<unsigned char>(c) & 0x80); }
inline bool Hex(char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }
inline bool Digit(char c) { return c >= '0' && c <= '9'; }
inline char Low(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
inline bool Same(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return Low(x) == Low(y); });
}

class Cleaner {
public:
    void Game(std::string_view name) {
        Add(name, "<game>");
        std::string plain; // without the marks a name on the box has and a file's name does not
        for (std::size_t i = 0; i < name.size();) {
            if (name.substr(i, 3) == "\xE2\x84\xA2") i += 3;
            else if (name.substr(i, 2) == "\xC2\xAE") i += 2;
            else plain += name[i++];
        }
        if (plain != name) Add(plain, "<game>");
    }
    void User(std::string_view name) { Add(name, "<user>"); }

    // `own`: a part whose long IDs are the app's own build.
    std::string Line(std::string_view line, bool own = false) {
        if (line.find("PLAY_REPORT n=") != std::string_view::npos) return "(a play report, left out)";
        std::string text = Files(line);
        std::string out;
        out.reserve(text.size());
        for (std::size_t i = 0; i < text.size();) {
            const std::string_view rest = std::string_view(text).substr(i);
            const bool start = i == 0 || !Word(text[i - 1]);
            if (start) {
                if (std::size_t took = Mail(rest)) {
                    out += "<mail>";
                    i += took;
                    continue;
                }
                if (const Name* name = Known(rest)) {
                    out += name->instead;
                    i += name->text.size();
                    continue;
                }
                if (std::size_t took = Said(rest)) { // title 'Some Game'
                    out += "title '<game>'";
                    i += took;
                    continue;
                }
                if (std::size_t took = i > 0 && text[i - 1] == '.' ? 0 : Address(rest)) {
                    out += "<address>";
                    i += took;
                    continue;
                }
            }
            if (rest.starts_with("://")) { // whose server it is
                out += "://<server>";
                i += 3;
                while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '/' && text[i] != '"' &&
                       text[i] != '\'' && text[i] != ')') ++i;
                continue;
            }
            if (Hex(text[i]) && (i == 0 || !Hex(text[i - 1]))) {
                std::size_t digits = 0;
                while (digits < rest.size() && Hex(rest[digits])) ++digits;
                if (!own && (digits >= 32 || (digits == 16 && (out.ends_with("build=") || out.ends_with("build_id="))))) {
                    out += "<id>";
                    i += digits;
                    continue;
                }
                if (digits == 16 && rest[0] == '0' && (rest[1] == '1' || rest[1] == '4') && rest.substr(2, 2) == "00") {
                    out += Title(rest.substr(0, 16));
                    i += 16;
                    continue;
                }
                out.append(rest.substr(0, digits));
                i += digits;
                continue;
            }
            out += text[i++];
        }
        return out;
    }

private:
    struct Name {
        std::string text, instead;
    };
    std::vector<Name> names_;          // the longest first
    std::vector<std::string> titles_;

    void Add(std::string_view name, const char* instead) {
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        if (name.size() < 2) return;
        names_.push_back({std::string(name), instead});
        std::stable_sort(names_.begin(), names_.end(), [](const Name& a, const Name& b) { return a.text.size() > b.text.size(); });
    }
    const Name* Known(std::string_view rest) const {
        for (const Name& name : names_)
            if (rest.size() >= name.text.size() && Low(rest[0]) == Low(name.text[0]) && Same(rest.substr(0, name.text.size()), name.text) &&
                (rest.size() == name.text.size() || !Word(rest[name.text.size()]) || !Word(name.text.back()))) return &name;
        return nullptr;
    }
    // A base game, its update (…800) and its DLC (+1000 and on) are one title.
    std::string Title(std::string_view id) {
        std::uint64_t number = std::stoull(std::string(id), nullptr, 16);
        const std::uint64_t low = number & 0xFFF;
        if ((number & 0x1000) != 0) number -= 0x1000;
        number &= ~std::uint64_t{0xFFF};
        const std::string base = std::to_string(number);
        auto at = std::find(titles_.begin(), titles_.end(), base);
        if (at == titles_.end()) at = titles_.insert(titles_.end(), base);
        std::string text = "<title " + std::to_string(at - titles_.begin() + 1);
        if (low != 0) {
            char part[16];
            std::snprintf(part, sizeof(part), "+%03x", static_cast<unsigned>(low));
            text += part;
        }
        return text + ">";
    }
    // 1.2.3.4 and fe80::1 (not a time, not a version, not std::); this machine's own stays.
    static std::size_t Address(std::string_view rest) {
        std::size_t i = 0;
        int parts = 0;
        while (parts < 4) {
            std::size_t digits = 0;
            unsigned value = 0;
            while (i + digits < rest.size() && digits < 4 && Digit(rest[i + digits])) value = value * 10 + (rest[i + digits++] - '0');
            if (digits == 0 || digits > 3 || value > 255) break;
            i += digits;
            if (++parts < 4) {
                if (i >= rest.size() || rest[i] != '.') break;
                ++i;
            }
        }
        if (parts == 4 && (i == rest.size() || (!Word(rest[i]) && (rest[i] != '.' || i + 1 == rest.size() || !Digit(rest[i + 1]))))) {
            const std::string_view all = rest.substr(0, i);
            return all == "127.0.0.1" || all == "0.0.0.0" ? 0 : i;
        }
        std::size_t end = 0;
        int colons = 0;
        bool twice = false, digit = false;
        while (end < rest.size() && (Hex(rest[end]) || rest[end] == ':')) {
            if (rest[end] == ':') ++colons, twice = twice || (end > 0 && rest[end - 1] == ':');
            digit = digit || Digit(rest[end]);
            ++end;
        }
        while (end > 0 && rest[end - 1] == ':') --end;
        if (digit && (colons >= 5 || (twice && colons >= 3)) && (end == rest.size() || !Word(rest[end]))) return end;
        return 0;
    }
    static std::size_t Said(std::string_view rest) {
        if (!rest.starts_with("title '")) return 0;
        // (a name may hold one: up to the last that ends it)
        std::size_t end = 7;
        while (end < rest.size() && !(rest[end] == '\'' && (end + 1 == rest.size() || !Word(rest[end + 1])))) ++end;
        return end < rest.size() && end > 7 ? end + 1 : 0;
    }
    static std::size_t Mail(std::string_view rest) {
        std::size_t at = 0;
        const auto part = [](char c) { return Word(c) || c == '.' || c == '-' || c == '_' || c == '+'; };
        while (at < rest.size() && part(rest[at])) ++at;
        if (at == 0 || at >= rest.size() || rest[at] != '@') return 0;
        std::size_t end = at + 1;
        bool dot = false;
        while (end < rest.size() && part(rest[end])) dot = dot || rest[end] == '.', ++end;
        return dot ? end : 0;
    }
    // "…/Some Game [v1].nsp" and "file Some Game.xci": the file's name, from the last sign before it that no name has.
    static std::string Files(std::string_view line) {
        std::string text(line);
        for (const std::string_view ending : {".nsp", ".xci", ".nsz", ".xcz", ".nup"}) {
            for (std::size_t from = 0; from < text.size();) {
                std::size_t at = from;
                while (at + ending.size() <= text.size() && !Same(std::string_view(text).substr(at, ending.size()), ending)) ++at;
                if (at + ending.size() > text.size()) break;
                const std::size_t end = at + ending.size();
                if ((end < text.size() && Word(text[end])) || at == 0 || text[at - 1] == ' ' || text[at - 1] == '*' || text[at - 1] == '>') {
                    from = end; // (".nup files", "*.nsp", or done)
                    continue;
                }
                // In a path up to its last "/" (a name may hold ", "), else up to what a line puts before a name.
                const auto back = [&](bool path) {
                    std::size_t begin = at;
                    while (begin > from && text[begin - 1] != '/' && text[begin - 1] != '"' &&
                           !(text[begin - 1] == ' ' && begin >= 2 && (text[begin - 2] == ':' || (!path && text[begin - 2] == ','))) &&
                           (path || (text[begin - 1] != '=' && !(begin >= 6 && std::string_view(text).substr(begin - 6, 6) == " file ")))) --begin;
                    return begin;
                };
                std::size_t begin = back(true);
                if (begin == 0 || text[begin - 1] != '/') begin = back(false);
                text.replace(begin, at - begin, "<file>");
                from = begin + 6 + ending.size();
            }
        }
        return text;
    }
};

struct Made {
    std::string file;  // empty: not made
    bool logs = false; // there was something to put in it
};

namespace detail {
inline bool Put(std::FILE* out, const std::string& path, const char* title, Cleaner& cleaner, bool own) {
    std::FILE* in = std::fopen(path.c_str(), "rb");
    if (!in) return false;
    std::error_code error;
    const std::uintmax_t bytes = fs::file_size(path, error);
    if (error || bytes == 0) {
        std::fclose(in);
        return false;
    }
    std::fprintf(out, "\n===== %s =====\n", title);
    const auto part = [&](std::uintmax_t from, std::size_t length, bool whole_lines) {
        std::string text(length, '\0');
        (void)std::fseek(in, static_cast<long>(from), SEEK_SET);
        text.resize(std::fread(text.data(), 1, length, in));
        std::size_t at = 0;
        if (whole_lines) at = std::min(text.find('\n'), text.size() - 1) + 1; // (its first line is cut)
        while (at < text.size()) {
            std::size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            std::string line = cleaner.Line(std::string_view(text).substr(at, end - at), own);
            line += '\n';
            std::fwrite(line.data(), 1, line.size(), out);
            at = end + 1;
        }
    };
    if (bytes <= kHead + kTail) part(0, static_cast<std::size_t>(bytes), false);
    else {
        // The head ends with a whole line: a name cut in two would not be known.
        std::string head(kHead, '\0');
        head.resize(std::fread(head.data(), 1, head.size(), in));
        const std::size_t last = head.rfind('\n');
        if (last != std::string::npos) part(0, last + 1, false);
        std::fputs("(... the middle is left out ...)\n", out);
        part(bytes - kTail, kTail, true);
    }
    std::fclose(in);
    return true;
}
} // namespace detail

// `logs`: the app's logs folder; `user_log`: the emulator's.
inline Made Make(const std::string& logs, const std::string& user_log, const std::string& version, Cleaner& cleaner) {
    Made made;
    const std::string target = logs + "/" + kFile, part = target + ".part";
    std::FILE* out = std::fopen(part.c_str(), "wb");
    if (!out) return made;
    std::fprintf(out, "%s\nNames of games, title IDs, users and addresses were taken out. Please look through it before you share it.\n",
                 version.c_str());
    std::string crash; // the newest: crash-YYYYMMDD-HHMMSS
    std::error_code error;
    for (fs::directory_iterator at(logs, error), end; !error && at != end; at.increment(error)) {
        const std::string name = at->path().filename().string();
        if (name.size() == 25 && name.starts_with("crash-") && name.ends_with(".txt") &&
            name.find_first_not_of("0123456789-", 6) == 21) crash = std::max(crash, name.substr(0, 21));
    }
    if (!crash.empty()) {
        made.logs |= detail::Put(out, logs + "/" + crash + ".txt", "the last crash", cleaner, true);
        made.logs |= detail::Put(out, logs + "/" + crash + "-stderr.log", "the last crash: app", cleaner, false);
        made.logs |= detail::Put(out, logs + "/" + crash + "-eden_log.txt", "the last crash: emulator", cleaner, false);
    }
    made.logs |= detail::Put(out, logs + "/stderr.prev.log", "app, before", cleaner, false);
    made.logs |= detail::Put(out, logs + "/stderr.log", "app", cleaner, false);
    made.logs |= detail::Put(out, user_log + "/eden_log.txt.old.txt", "emulator, before", cleaner, false);
    made.logs |= detail::Put(out, user_log + "/eden_log.txt", "emulator", cleaner, false);
    const bool written = std::ferror(out) == 0;
    const bool closed = std::fclose(out) == 0;
    if (made.logs && written && closed && std::rename(part.c_str(), target.c_str()) == 0) made.file = target;
    else (void)std::remove(part.c_str());
    return made;
}
} // namespace Eden::ShareLogs
