// SPDX-License-Identifier: GPL-3.0-or-later
// A fresh process for what comes after a game (and, when asked, for the game itself).
//
// A game and the launcher run in one process. What a game leaves behind stays with the process:
// the pool of direct memory in pieces (the heap's pieces and thread stacks between where the
// game's memory and graphics were), the driver's own heap, the heap's arenas, JIT address space.
// The next game then starts from less than the first one had ("pool largest free block 68 MiB"
// late in a long run of games, where a start of the app has gigabytes in one block).
//
// So when a game has ended and everything of it has been stopped and written (the core is gone,
// its files are closed), the app asks the system to start it again (src/lifecycle.c,
// eden_restart_app: what a crash report and a stop that takes too long already do) and the new
// process carries on where this one would have: the launcher on the page the game was started
// from, with the notice of a start that failed, or the same game again (a start that faulted
// early, Square on the screen of a start that failed). The system gives back everything the old
// process held, which no cleanup inside the process can promise.
//
// What the next process is to do is a note in the logs folder, written before the restart and
// taken (read and removed) once by the next start: the restart itself passes no arguments. A note
// older than kMaxAgeMs is not followed (the app was closed in between and opened by hand later).
//
// EDEN_FRESH_START (env.txt) or "memory": { "fresh_start": ... } in the settings file:
//   0 / "off"         the default (user, 2026-12-17: no full relaunch): everything in one process,
//                     cleaned up in place after each game
//   1 / "after_game"  a fresh process after every game
//   2 / "always"      also a fresh process for every game started from the launcher (the game
//                     then runs in a process that has not shown the launcher either; one more
//                     start of the app before each game)
// When the system refuses the restart, or it cannot be used (a multiplayer room is joined: its
// connection lives in the process; the game is on a network share, which the launcher connects),
// the app carries on in the same process as before.
//
// The format and the choice of mode are plain C++ (checked on a PC by fresh_start_check.cpp).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace Eden::FreshStart {

enum class Mode { off = 0, after_game = 1, always = 2 };
enum class Next { launcher, game };

inline constexpr long long kMaxAgeMs = 120'000;
inline constexpr const char* kNoteName = "fresh-start.txt";

struct Request {
    Next next = Next::launcher;
    std::string game;             // next == game: the file to start
    unsigned origin = 0;          // where the game was started from (boot_watch.h, Place)
    bool forwarded = false;       // the game came from a forwarded launch (--rom, autoboot.txt)
    bool exit_after_game = false; // --exit-after-game of that launch
    unsigned retries = 0;         // the starts that faulted early so far (main.cpp, guest_fault_retries)
    bool library = false;         // next == launcher: open on the Library, the last game chosen
    bool settle = false;          // the display is going back from 120 Hz (display_refresh.h)
    int user = -1;                // the PS5 user who started the app (app_user.h; negative: not known)
    std::string notice;           // next == launcher: why the game ended, for the launcher's notice
    long long at_ms = 0;          // when it was written (the wall clock)
};

// The switch's value (EDEN_FRESH_START) first, then the settings file's ("memory/fresh_start": a
// word, a number as text, or true/false as "1"/"0"). Anything else: the default.
inline Mode ModeOf(const char* environment, std::string_view setting, Mode fallback = Mode::off) {
    const auto read = [](std::string_view text) -> std::optional<Mode> {
        if (text == "0" || text == "off" || text == "false") return Mode::off;
        if (text == "1" || text == "after_game" || text == "on" || text == "true") return Mode::after_game;
        if (text == "2" || text == "always") return Mode::always;
        return std::nullopt;
    };
    if (environment != nullptr)
        if (const auto mode = read(environment)) return *mode;
    if (const auto mode = read(setting)) return *mode;
    return fallback;
}

inline const char* ModeName(Mode mode) {
    return mode == Mode::off ? "off" : mode == Mode::always ? "always" : "after_game";
}

inline long long WallMs() {
    timespec now{};
#ifdef _WIN32
    if (std::timespec_get(&now, TIME_UTC) == 0) return 0;
#else
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return 0;
#endif
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1'000'000;
}

namespace detail {
// One line a value: a line end and a backslash inside a value are written with a backslash.
inline std::string Escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}
inline std::string Unescape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 == text.size()) {
            out += text[i];
            continue;
        }
        const char next = text[++i];
        out += next == 'n' ? '\n' : next == 'r' ? '\r' : next;
    }
    return out;
}
inline std::optional<unsigned long long> Number(std::string_view text) {
    if (text.empty() || text.size() > 18) return std::nullopt;
    unsigned long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    return value;
}
} // namespace detail

inline constexpr std::string_view kHeader = "fresh-start 1";
inline constexpr std::string_view kEnd = "end";

inline std::string Compose(const Request& request) {
    std::string text{kHeader};
    text += "\nat=" + std::to_string(request.at_ms);
    text += std::string{"\nnext="} + (request.next == Next::game ? "game" : "launcher");
    text += "\ngame=" + detail::Escape(request.game);
    text += "\norigin=" + std::to_string(request.origin);
    text += std::string{"\nforwarded="} + (request.forwarded ? "1" : "0");
    text += std::string{"\nexit_after_game="} + (request.exit_after_game ? "1" : "0");
    text += "\nretries=" + std::to_string(request.retries);
    text += std::string{"\nlibrary="} + (request.library ? "1" : "0");
    text += std::string{"\nsettle="} + (request.settle ? "1" : "0");
    if (request.user >= 0) text += "\nuser=" + std::to_string(request.user);
    text += "\nnotice=" + detail::Escape(request.notice);
    text += "\n";
    text += kEnd;
    text += "\n";
    return text;
}

// A note as Compose writes it, whole: its first line and its last ("end": a note cut short by a
// full disk or a process that ended while writing is not followed). Unknown lines are skipped.
inline std::optional<Request> Parse(std::string_view text) {
    Request request;
    bool header = false, ended = false, has_next = false;
    while (!text.empty()) {
        const auto line_end = text.find('\n');
        std::string_view line = text.substr(0, line_end);
        text.remove_prefix(line_end == std::string_view::npos ? text.size() : line_end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!header) {
            if (line != kHeader) return std::nullopt;
            header = true;
            continue;
        }
        if (ended) return std::nullopt; // nothing comes after the end
        if (line == kEnd) {
            ended = true;
            continue;
        }
        const auto split = line.find('=');
        if (split == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, split), value = line.substr(split + 1);
        const auto number = detail::Number(value);
        const auto flag = [&](bool* target) {
            if (value != "0" && value != "1") return false;
            *target = value == "1";
            return true;
        };
        if (key == "at") {
            if (!number) return std::nullopt;
            request.at_ms = static_cast<long long>(*number);
        } else if (key == "next") {
            if (value != "game" && value != "launcher") return std::nullopt;
            request.next = value == "game" ? Next::game : Next::launcher;
            has_next = true;
        } else if (key == "game") {
            request.game = detail::Unescape(value);
        } else if (key == "origin") {
            if (!number || *number > 2) return std::nullopt;
            request.origin = static_cast<unsigned>(*number);
        } else if (key == "forwarded") {
            if (!flag(&request.forwarded)) return std::nullopt;
        } else if (key == "exit_after_game") {
            if (!flag(&request.exit_after_game)) return std::nullopt;
        } else if (key == "retries") {
            if (!number || *number > 1000) return std::nullopt;
            request.retries = static_cast<unsigned>(*number);
        } else if (key == "library") {
            if (!flag(&request.library)) return std::nullopt;
        } else if (key == "settle") {
            if (!flag(&request.settle)) return std::nullopt;
        } else if (key == "user") {
            if (!number || *number > 0x7FFFFFFF) return std::nullopt;
            request.user = static_cast<int>(*number);
        } else if (key == "notice") {
            request.notice = detail::Unescape(value);
        }
    }
    if (!header || !ended || !has_next) return std::nullopt;
    if (request.next == Next::game && request.game.empty()) return std::nullopt;
    return request;
}

// Whether a note written at `at_ms` is still followed at `now_ms`. The wall clock may have been
// set in between: a note from the future by more than the limit is as stale as an old one.
inline bool Recent(long long at_ms, long long now_ms, long long limit_ms = kMaxAgeMs) {
    if (at_ms <= 0 || now_ms <= 0) return false;
    const long long age = now_ms - at_ms;
    return age >= -limit_ms && age <= limit_ms;
}

// Writes the note, all of it or none: beside it first, then renamed over it.
inline bool Write(const std::string& path, const Request& request) {
    const std::string text = Compose(request);
    const std::string beside = path + ".new";
    std::FILE* const file = std::fopen(beside.c_str(), "wb");
    if (file == nullptr) return false;
    bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    ok = std::fflush(file) == 0 && ok;
#ifndef _WIN32
    ok = fsync(fileno(file)) == 0 && ok;
#endif
    ok = std::fclose(file) == 0 && ok;
#ifdef _WIN32
    (void)std::remove(path.c_str());
#endif
    ok = ok && std::rename(beside.c_str(), path.c_str()) == 0;
    if (!ok) (void)std::remove(beside.c_str());
    return ok;
}

// The note the last process left, taken: it is removed before it is followed, so a start that
// fails with it is not repeated by the next one. Nothing when there is none, when it could not be
// removed, when it is damaged or when it is not recent. *age_ms: how long ago it was written.
inline std::optional<Request> Take(const std::string& path, long long now_ms, long long* age_ms = nullptr,
                                   long long limit_ms = kMaxAgeMs) {
    (void)std::remove((path + ".new").c_str());
    std::FILE* const file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return std::nullopt;
    std::string text;
    char buffer[1024];
    for (std::size_t got; text.size() < 64 * 1024 && (got = std::fread(buffer, 1, sizeof(buffer), file)) > 0;)
        text.append(buffer, got);
    (void)std::fclose(file);
    if (std::remove(path.c_str()) != 0) return std::nullopt;
    auto request = Parse(text);
    if (!request || !Recent(request->at_ms, now_ms, limit_ms)) return std::nullopt;
    if (age_ms != nullptr) *age_ms = now_ms - request->at_ms;
    return request;
}

} // namespace Eden::FreshStart
