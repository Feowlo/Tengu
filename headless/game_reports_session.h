// SPDX-License-Identifier: GPL-3.0-or-later
// What a game session leaves for the reports on how well games run (game_reports.h).
//
// The crash handler may do very little (crash_report.h), so it does nothing for this. As a game starts, a small file says which
// one runs, with its version and the mods that are on. The next start of the app puts that together with the crash report the
// handler wrote. A session that ended well took its file away; one that the player closed from the PS5's menu left the file and
// no crash report: neither is a crash. Unless the game hung: the watchdog (hang_stacks.h) says so in hang.txt while it does.
//
// <folder>/session.json   the game that runs
// <folder>/hang.txt       since when it shows nothing new (Unix time)
// <folder>/last.json      of each game its last start: what the page for a report begins with
#pragma once
#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "game_reports.h"
#include "storage_paths.h"

namespace Eden::GameReports {

inline std::string Folder() { return DataDir() + "/game-reports"; }

inline constexpr std::size_t kMostGames = 300; // whose last start is kept

inline std::string SessionFile(const std::string& folder) { return folder + "/session.json"; }
inline std::string HangFile(const std::string& folder) { return folder + "/hang.txt"; }
inline std::string LastFile(const std::string& folder) { return folder + "/last.json"; }

struct Session {
    Facts of;
    std::int64_t started = 0;
};

inline Json SessionJson(const Session& s) {
    Json mods = Json::array();
    for (const std::string& mod : s.of.mods) mods.push_back(mod);
    Json json = {{"title", s.of.title}, {"name", s.of.name}, {"version", s.of.version}, {"app", s.of.app}, {"mods", std::move(mods)}, {"frames", s.of.frames}, {"target", s.of.target}, {"started", s.started}};
    if (s.of.settings) json["settings"] = *s.of.settings;
    return json;
}
// Without a title: it is none.
inline Session SessionOf(const Json& json) {
    Session s;
    if (!json.is_object()) return s;
    for (const auto& [key, to] : {std::pair{"title", &s.of.title}, {"name", &s.of.name}, {"version", &s.of.version}, {"app", &s.of.app}})
        if (const auto at = json.find(key); at != json.end() && at->is_string()) *to = at->get<std::string>();
    if (const auto at = json.find("mods"); at != json.end() && at->is_array())
        for (const Json& mod : *at)
            if (mod.is_string()) s.of.mods.push_back(mod.get<std::string>());
    if (const auto at = json.find("frames"); at != json.end() && at->is_number_integer()) s.of.frames = std::clamp(at->get<int>(), -1, 1);
    if (const auto at = json.find("target"); at != json.end() && at->is_number_integer()) s.of.target = at->get<int>();
    if (const auto at = json.find("settings"); at != json.end() && at->is_array()) {
        s.of.settings.emplace();
        for (const Json& one : *at)
            if (one.is_string()) s.of.settings->push_back(one.get<std::string>());
    }
    if (const auto at = json.find("started"); at != json.end() && at->is_number_integer()) s.started = at->get<std::int64_t>();
    if (s.of.title.size() != 16 || s.of.title.find_first_not_of("0123456789ABCDEF") != std::string::npos) s.of.title.clear();
    return s;
}
inline Json ReadJson(const std::string& file) { return Json::parse(Achievements::Sharing::ReadUpTo(file, 2u << 20), nullptr, false); }
inline bool WriteJson(const std::string& file, const Json& json) {
    return Settings::WriteFile(file, json.dump(1, ' ', false, Json::error_handler_t::replace) + "\n");
}
inline Session ReadSession(const std::string& folder) { return SessionOf(ReadJson(SessionFile(folder))); }

// A game starts, or more is known of the one that does.
inline void NoteSession(const std::string& folder, const Session& session) {
    if (session.of.title.empty()) return;
    (void)::mkdir(folder.c_str(), 0777);
    (void)::unlink(HangFile(folder).c_str());
    (void)WriteJson(SessionFile(folder), SessionJson(session));
    Json last = ReadJson(LastFile(folder));
    if (!last.is_object()) last = Json::object();
    // (While it loads its name and version are not known yet: those of the time before are not made less.)
    if (session.of.version.empty() && last.contains(session.of.title)) return;
    last.erase(session.of.title);
    while (last.size() >= kMostGames) last.erase(last.begin()); // (in the order they were started: the oldest first)
    last[session.of.title] = SessionJson(session);
    (void)WriteJson(LastFile(folder), last);
}
inline Session LastStart(const std::string& folder, const std::string& title) {
    const Json last = ReadJson(LastFile(folder));
    return last.is_object() && last.contains(title) ? SessionOf(last[title]) : Session{};
}
// The session is over and looked at.
inline void EndSession(const std::string& folder) {
    (void)::unlink(SessionFile(folder).c_str());
    (void)::unlink(HangFile(folder).c_str());
}
// The running game hangs, or goes on after all.
inline void NoteHang(const std::string& folder, bool hangs, std::int64_t since) {
    struct stat info{};
    if (!hangs) (void)::unlink(HangFile(folder).c_str());
    else if (::stat(SessionFile(folder).c_str(), &info) == 0) (void)Settings::WriteFile(HangFile(folder), std::to_string(since) + "\n");
}
// Since when it hangs; 0: it does not.
inline std::int64_t HangsSince(const std::string& folder) {
    return std::max(std::strtoll(Achievements::Sharing::ReadUpTo(HangFile(folder), 32).c_str(), nullptr, 10), 0ll);
}
// It hung and was closed or left.
inline bool TakeHang(const std::string& folder, const Session& session, std::int64_t since, std::int64_t now) {
    if (since == 0 || session.of.title.empty()) return false;
    return AddCrash(folder, {session.of, "hang", 0, {}, std::max<std::int64_t>(since - session.started, 0)}, now);
}

// What a crash report says for this (crash_report.cpp, Compose): its first lines, up to the registers.
struct CrashFacts {
    bool game = false; // a game with this title was running, not the menu
    std::string kind = "signal", place;
    int signal = 0;
};
// Less than this left of all memory, in one piece: the crash came from that, wherever it was. (Games that run leave hundreds; those
// that crashed for want of memory had 1 to 3.)
inline constexpr int kNoMemoryMiB = 16;

// What the report's reason says; "": nothing of these.
inline std::string KindOf(std::string_view reason) {
    const auto has = [&](std::initializer_list<std::string_view> words) {
        return std::any_of(words.begin(), words.end(), [&](std::string_view word) { return reason.find(word) != std::string_view::npos; });
    };
    if (has({"bad_alloc", "out of memory", "OUT_OF_DEVICE_MEMORY", "OUT_OF_HOST_MEMORY"})) return "memory";
    return has({"graphics stopped", "DEVICE_LOST"}) ? "graphics" : "";
}
inline CrashFacts ReadCrash(std::string_view report, const std::string& title) {
    static constexpr std::pair<std::string_view, int> kSignals[] = {{"SIGSEGV", SIGSEGV}, {"SIGBUS", SIGBUS}, {"SIGILL", SIGILL}, {"SIGFPE", SIGFPE},
                                                                    {"SIGABRT", SIGABRT}, {"SIGSYS", SIGSYS}, {"SIGTRAP", SIGTRAP}};
    CrashFacts facts;
    while (!report.empty()) {
        const std::size_t end = std::min(report.find('\n'), report.size());
        std::string_view line = report.substr(0, end);
        report.remove_prefix(std::min(end + 1, report.size()));
        if (line.starts_with("registers:")) break;
        if (line.starts_with("what: ")) {
            for (const auto& [name, number] : kSignals)
                if (line.substr(6).starts_with(name)) facts.signal = number;
        } else if (line.starts_with("reason: ")) {
            if (std::string kind = KindOf(line); !kind.empty()) facts.kind = std::move(kind);
        } else if (constexpr std::string_view kLeft = "memory: largest free block "; line.starts_with(kLeft)) {
            // ("unknown": the console did not say.)
            int left = 0;
            const std::string_view number = line.substr(kLeft.size());
            const auto read = std::from_chars(number.data(), number.data() + number.size(), left);
            if (read.ec == std::errc{} && std::string_view(read.ptr, number.data() + number.size()).starts_with(" MiB") && left < kNoMemoryMiB)
                facts.kind = "memory";
        } else if (constexpr std::string_view kWhere = "where: eboot+0x"; line.starts_with(kWhere)) {
            // (An address outside the app's code says nothing on another console: it is left out.)
            const std::string_view offset = line.substr(kWhere.size());
            const std::size_t digits = std::min(offset.find_first_not_of("0123456789abcdef"), offset.size());
            if (digits >= 1 && digits <= 10) facts.place = "app+" + std::string(offset.substr(0, digits));
        } else if (line.starts_with("running: game ")) {
            // "running: game <file> (<title ID>), ...". The ID may be an update's: the last three digits do not count.
            std::string wanted = "(" + title.substr(0, 13);
            for (char& c : wanted) c = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
            const std::size_t at = title.size() == 16 ? line.find(wanted) : std::string_view::npos;
            facts.game = at != std::string_view::npos && line.substr(at).size() > 17 && line[at + 17] == ')';
        }
    }
    return facts;
}

// At startup, before anything else starts a game: what the run before left. report: its crash report's file (crash_report.h,
// Last::report), "" when it did not crash. True: a crash was noted for the site.
inline bool TakeCrash(const std::string& folder, const std::string& report, std::int64_t now) {
    struct stat info{};
    if (::stat(SessionFile(folder).c_str(), &info) != 0) return false;
    const Session session = ReadSession(folder);
    const std::int64_t hangs = HangsSince(folder);
    EndSession(folder); // (looked at once)
    if (session.of.title.empty()) return false;
    if (report.empty()) return TakeHang(folder, session, hangs, now);
    const CrashFacts facts = ReadCrash(Achievements::Sharing::ReadUpTo(report, 65536), session.of.title);
    if (!facts.game) return false;
    // (The report was written as it crashed.)
    const std::int64_t ended = ::stat(report.c_str(), &info) == 0 ? static_cast<std::int64_t>(info.st_mtime) : session.started;
    return AddCrash(folder, {session.of, facts.kind, facts.signal, facts.place, std::max<std::int64_t>(ended - session.started, 0)}, now);
}
// The player left the game, or it ended itself. One that hung until then is noted.
inline void Left(const std::string& folder, std::int64_t now) {
    const Session session = ReadSession(folder);
    const std::int64_t hangs = HangsSince(folder);
    EndSession(folder);
    (void)TakeHang(folder, session, hangs, now);
}
// The game stopped with an error and the app goes on: the session's file has done its work.
inline bool Stopped(const std::string& folder, const char* kind, std::int64_t now) {
    const Session session = ReadSession(folder);
    EndSession(folder);
    return !session.of.title.empty() && AddCrash(folder, {session.of, kind, 0, {}, std::max<std::int64_t>(now - session.started, 0)}, now);
}

} // namespace Eden::GameReports
