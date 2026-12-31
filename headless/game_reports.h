// SPDX-License-Identifier: GPL-3.0-or-later
// Reports on how well a game runs, on their way to the site that lists them (its own service): what one
// may hold, the queue, and sending. No drawing and no libcurl in here: eglantineps5/game_reporting.cpp has the thread and the
// requests, its check a made-up server. What a game session leaves behind: game_reports_session.h.
//
// What is sent, and all of it (CrashBody, ReportBody):
//   POST <server>/v1/crash    by itself after a game crashed, and only after the player said yes (Choice)
//   POST <server>/v1/report   what the player says of a game, when they press Send
// Never: where files are, what was in memory, saves, keys, pictures, or anything that names the console or the player. A
// report's number is random and belongs to that report alone.
//
// <folder>/reports.json holds the queue and when to ask again. <folder>/crash-reports.txt: "yes" or "no", the player's answer.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "achievements/sharing.h"
#include "app_signature.h"
#include "game_name.h"
#include "game_reports_notice.h"
#include "settings_store.h"

namespace Eden::GameReports {
using Json = nlohmann::ordered_json;

inline constexpr std::int64_t kMinute = 60, kHour = 3600, kDay = 86400;
inline constexpr std::int64_t kOldest = 28 * kDay;   // what is older is thrown away (the server knows a number for 6 weeks)
inline constexpr std::int64_t kLookAgain = 6 * kHour; // whether the site takes reports in
inline constexpr std::size_t kMost = 30;              // reports that wait
inline constexpr std::size_t kMostRecent = 40;        // crashes remembered for a day, so that each goes once
inline constexpr std::size_t kLongestBody = 8192;     // (the longest the site takes)
inline constexpr std::size_t kNameLetters = 80, kModLetters = 60, kMostMods = 20, kNoteLetters = 300;

// ---- what a report may hold ----

// A text as the server keeps it: one line, single spaces, nothing that has no shape or turns the writing round. Letters are
// counted as the server does (UTF-16). Not UTF-8: "".
inline std::string Plain(std::string_view text, std::size_t most) {
    std::string out;
    std::size_t letters = 0;
    bool space = false;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        char32_t c = 0;
        if (!NextNameCharacter(text, at, c)) return {};
        if (c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
            c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000) {
            space = !out.empty();
            continue;
        }
        if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0xad || c == 0x61c || c == 0x180e || (c >= 0x200b && c <= 0x200f) ||
            (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || (c >= 0xe000 && c <= 0xf8ff) || c == 0xfeff ||
            (c >= 0xfff0 && c <= 0xfffb) || (c & 0xfffe) == 0xfffe || c >= 0xe0000)
            continue;
        const std::size_t wide = c > 0xffff ? 2 : 1;
        if (letters + wide + (space ? 1 : 0) > most) break;
        if (space) out += ' ';
        letters += wide + (space ? 1 : 0);
        space = false;
        out.append(text.substr(start, at - start));
    }
    return out;
}
// A mod's or a game's name. One that is a path, or that the server would not take as a name, is none.
inline std::string NameOf(std::string_view text, std::size_t most) {
    if (text.find_first_of("/\\<>{}") != std::string_view::npos) return {};
    std::string name = Plain(text, most);
    return UsableName(name) ? name : std::string{};
}
// "1.2.0", "v1.2.0" -> "1.2.0"; "" for what is no version. least: so many numbers (4 at most), of so many digits; letter: one may follow.
inline std::string NumbersOf(std::string_view text, std::size_t least, std::size_t digits, bool letter) {
    while (!text.empty() && (text.front() == ' ' || text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    const std::string whole(text);
    if (letter && !text.empty() && text.back() >= 'a' && text.back() <= 'z') text.remove_suffix(1);
    std::size_t parts = 0;
    for (;; ++parts) {
        const std::size_t end = std::min(text.find('.'), text.size());
        if (end == 0 || end > digits || text.substr(0, end).find_first_not_of("0123456789") != std::string_view::npos) return {};
        if (end == text.size()) break;
        text.remove_prefix(end + 1);
    }
    return parts + 1 >= least && parts + 1 <= 4 ? whole : std::string{};
}
inline std::string VersionOf(std::string_view text) { return NumbersOf(text, 1, 5, true); }
inline std::string AppVersionOf(std::string_view text) {
    const std::string version = NumbersOf(text.substr(0, text.find_first_of("-+ ")), 2, 3, false);
    return version.empty() ? "0.0" : version;
}
// The ID of the game itself, as the server names it: an update's belongs to its game. "" for what is no game.
inline std::string TitleOf(std::uint64_t title) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(title & ~0xFFFull));
    return title < 0x1000 || text[0] != '0' ? std::string{} : text;
}

struct Facts {
    std::string title;             // TitleOf
    std::string name;              // the game's own American English name; "": not known
    std::string version, app;      // what the game shows; the app's
    std::vector<std::string> mods; // those that were on
    int frames = -1;               // frame generation: 1 on, 0 off, -1 not known
    int target = 0;                // the rate it aimed for, 60, 90 or 120; 0: not said
    std::optional<std::vector<std::string>> settings = std::nullopt; // some of kSettings: those that were changed; none: not said
};
struct Crash {
    Facts of;
    std::string kind = "signal"; // signal, memory, graphics, game, hang
    int signal = 0;
    std::string place;           // "app+1a2b3c"; "": not known
    std::int64_t played = 0;     // seconds
};
struct Said {
    Facts of;
    std::string status;                // one of kStatuses
    std::vector<std::string> problems; // some of kProblems
    std::string note;
    int after = -1;                    // when it first happened: a step of kAfter; -1: not said
};

inline Json Begin(const std::string& id, const Facts& of) {
    Json body;
    body["id"] = id, body["title"] = of.title;
    if (std::string name = NameOf(of.name, kNameLetters); !name.empty()) body["name"] = std::move(name);
    body["version"] = VersionOf(of.version), body["app"] = AppVersionOf(of.app), body["mods"] = Json::array();
    for (const std::string& mod : of.mods)
        if (body["mods"].size() < kMostMods) body["mods"].push_back(NameOf(mod, kModLetters)); // ("": a mod without a name)
    if (of.frames >= 0) body["frames"] = of.frames > 0;
    if (of.frames > 0 && (of.target == 60 || of.target == 90 || of.target == 120)) body["target"] = of.target;
    if (of.settings) {
        body["settings"] = Json::array();
        for (const std::string_view one : kSettings)
            if (std::find(of.settings->begin(), of.settings->end(), one) != of.settings->end()) body["settings"].push_back(one);
    }
    return body;
}
inline std::string CrashBody(const std::string& id, const Crash& crash) {
    Json body = Begin(id, crash.of);
    body["kind"] = crash.kind, body["signal"] = std::clamp(crash.signal, 0, 255), body["place"] = crash.place;
    body["played"] = std::clamp<std::int64_t>(crash.played, 0, 30 * kDay);
    return body.dump();
}
inline std::string ReportBody(const std::string& id, const Said& said) {
    Json body = Begin(id, said.of);
    body["status"] = said.status, body["problems"] = Json::array();
    for (const std::string_view one : kProblems)
        if (std::find(said.problems.begin(), said.problems.end(), one) != said.problems.end()) body["problems"].push_back(one);
    body["note"] = Plain(said.note, kNoteLetters);
    if (said.after >= 0 && said.after < static_cast<int>(std::size(kAfter))) body["after"] = said.after;
    return body.dump();
}
// What makes two crashes the same (all but the number, the name and how long was played).
inline std::string Same(const Crash& crash) {
    Json body = Json::parse(CrashBody({}, crash));
    for (const char* key : {"id", "name", "played", "signal"}) body.erase(key);
    return body.dump();
}

// ---- the player's answer ----

enum class Choice { open, yes, no }; // open: not asked yet, and nothing is sent
inline std::string ChoiceFile(const std::string& folder) { return folder + "/crash-reports.txt"; }
inline Choice ReadChoice(const std::string& folder) {
    const std::string said = Achievements::Sharing::ReadUpTo(ChoiceFile(folder), 16);
    return said == "yes\n" ? Choice::yes : said == "no\n" ? Choice::no : Choice::open;
}

// ---- the queue ----

struct Item {
    std::string id;    // its number, the same each time it is sent
    bool crash = false;
    std::string body;
    std::int64_t at = 0;    // when it was made
    std::int64_t after = 0; // not before (the server takes in no new games at the moment)
};
struct State {
    bool open = false;           // the site takes reports in, as far as is known
    std::int64_t look = 0;       // when to ask that again
    std::int64_t until = 0;      // nothing is sent before (the site did not answer)
    int failures = 0;            // in a row
    std::int64_t crash_until = 0, report_until = 0; // the day's share of either kind is used up
    std::vector<Item> queue;     // oldest first
    std::vector<std::pair<std::string, std::int64_t>> recent; // crashes of the last day (Same)
};

inline std::string StateFile(const std::string& folder) { return folder + "/reports.json"; }

inline bool IsNumber(std::string_view id) { return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos; }

// A file that is damaged is none; an entry that is not one is left out.
inline State ReadState(const std::string& folder) {
    State state;
    const Json file = Json::parse(Achievements::Sharing::ReadUpTo(StateFile(folder), 2u << 20), nullptr, false);
    if (!file.is_object()) return state;
    const auto number = [](const Json& of, const char* key) {
        const auto at = of.find(key);
        return at != of.end() && at->is_number_integer() ? std::max<std::int64_t>(at->get<std::int64_t>(), 0) : std::int64_t{0};
    };
    const auto text = [](const Json& of, const char* key) {
        const auto at = of.find(key);
        return at != of.end() && at->is_string() ? at->get<std::string>() : std::string{};
    };
    state.open = file.value("open", Json{}) == Json(true);
    state.look = number(file, "look"), state.until = number(file, "until");
    state.failures = static_cast<int>(std::min<std::int64_t>(number(file, "failures"), 10));
    state.crash_until = number(file, "crash_until"), state.report_until = number(file, "report_until");
    for (const Json& one : file.value("queue", Json::array())) {
        if (!one.is_object() || state.queue.size() >= kMost) continue;
        Item item{text(one, "id"), text(one, "kind") == "crash", text(one, "body"), number(one, "at"), number(one, "after")};
        const Json body = Json::parse(item.body, nullptr, false);
        if (IsNumber(item.id) && item.body.size() <= kLongestBody && body.is_object() && text(body, "id") == item.id) state.queue.push_back(std::move(item));
    }
    for (const Json& one : file.value("recent", Json::array()))
        if (one.is_object() && state.recent.size() < kMostRecent) state.recent.emplace_back(text(one, "same"), number(one, "at"));
    return state;
}
inline bool WriteState(const std::string& folder, const State& state) {
    Json file{{"open", state.open}, {"look", state.look}, {"until", state.until}, {"failures", state.failures},
              {"crash_until", state.crash_until}, {"report_until", state.report_until}, {"queue", Json::array()}, {"recent", Json::array()}};
    for (const Item& item : state.queue)
        file["queue"].push_back({{"id", item.id}, {"kind", item.crash ? "crash" : "report"}, {"at", item.at}, {"after", item.after}, {"body", item.body}});
    for (const auto& [same, at] : state.recent) file["recent"].push_back({{"same", same}, {"at", at}});
    (void)::mkdir(folder.c_str(), 0777);
    return Settings::WriteFile(StateFile(folder), file.dump(1, ' ', false, Json::error_handler_t::replace) + "\n");
}

// One change to the file at a time: the menu adds while the thread beside it sends.
inline std::mutex& Lock() {
    static std::mutex lock;
    return lock;
}
template <class Edit>
bool Change(const std::string& folder, Edit&& edit) {
    const std::lock_guard lock(Lock());
    State state = ReadState(folder);
    return edit(state) && WriteState(folder, state);
}
inline State Look(const std::string& folder) {
    const std::lock_guard lock(Lock());
    return ReadState(folder);
}

// What is too old goes. A time still to come is the mark of a clock that was wrong: it counts as now. True: something changed.
inline bool Tidy(State& state, std::int64_t now) {
    bool changed = false;
    const auto no_later = [&](std::int64_t& time, std::int64_t most) {
        if (time > most) time = now, changed = true;
    };
    for (Item& item : state.queue) no_later(item.at, now), no_later(item.after, now + kDay + kHour);
    for (std::int64_t* time : {&state.look, &state.until, &state.crash_until, &state.report_until}) no_later(*time, now + kDay + kHour);
    changed |= std::erase_if(state.queue, [&](const Item& item) { return now - item.at > kOldest; }) != 0;
    changed |= std::erase_if(state.recent, [&](const auto& one) { return one.second > now || now - one.second >= kDay; }) != 0;
    return changed;
}
// One more. Without room the oldest crash goes, and without one the oldest report.
inline void Put(State& state, Item item) {
    while (state.queue.size() >= kMost) {
        const auto crash = std::find_if(state.queue.begin(), state.queue.end(), [](const Item& one) { return one.crash; });
        state.queue.erase(crash != state.queue.end() ? crash : state.queue.begin());
    }
    state.queue.push_back(std::move(item));
}

// A crash, to be sent once the player has agreed. False: they said no, the same one was noted within a day, or nothing can be sent.
inline bool AddCrash(const std::string& folder, const Crash& crash, std::int64_t now) {
    if (crash.of.title.empty() || ReadChoice(folder) == Choice::no) return false;
    return Change(folder, [&](State& state) {
        Tidy(state, now);
        const std::string same = Same(crash), id = AppSignature::RandomId();
        if (std::any_of(state.recent.begin(), state.recent.end(), [&](const auto& one) { return one.first == same; })) return false;
        if (state.recent.size() >= kMostRecent) state.recent.erase(state.recent.begin());
        state.recent.emplace_back(same, now);
        Put(state, {id, true, CrashBody(id, crash), now});
        return true;
    });
}
// What the player says. Its number; "": it could not be kept.
inline std::string AddReport(const std::string& folder, const Said& said, std::int64_t now) {
    const std::string id = AppSignature::RandomId();
    if (said.of.title.empty() || std::find(std::begin(kStatuses), std::end(kStatuses), said.status) == std::end(kStatuses)) return {};
    const bool kept = Change(folder, [&](State& state) {
        Tidy(state, now);
        Put(state, {id, false, ReportBody(id, said), now});
        return true;
    });
    return kept ? id : std::string{};
}
// The answer to "Send crash reports?". After a no, those that wait are thrown away.
inline bool WriteChoice(const std::string& folder, bool yes) {
    (void)::mkdir(folder.c_str(), 0777);
    if (!Settings::WriteFile(ChoiceFile(folder), yes ? "yes\n" : "no\n")) return false;
    if (yes) return true;
    (void)Change(folder, [](State& state) { return std::erase_if(state.queue, [](const Item& item) { return item.crash; }) != 0; });
    return true;
}

// ---- sending ----

struct Client {
    std::string folder, server;
    std::function<std::int64_t()> now;
    std::function<bool()> may; // false: the launcher closes, and with it the request under way
    std::function<Achievements::Sharing::Answer(const std::string& url, const std::string* post)> ask; // post: null for a GET
    bool can_send = true;      // false: a build without the app's secret (app_signature.h). It sends and asks nothing
};
// What became of the report the player waits for.
struct Outcome {
    bool taken = false, shown = false;
    std::string why;  // else the server's word for it, "offline" or "disk"; what is not `gone` waits and is sent later
    bool gone = false;
};

// The server's own answer. Another's (its host, a hotel's network) has no `why`.
struct Words {
    bool ok = false, shown = false;
    std::string why;
};
inline Words Read(const Achievements::Sharing::Answer& answer) {
    const auto said = nlohmann::json::parse(answer.body, nullptr, false);
    if (!said.is_object() || !said.contains("ok") || !said["ok"].is_boolean()) return {};
    if (said["ok"].get<bool>()) return {true, !said.contains("shown") || said["shown"] == true, {}};
    return {false, false, said.contains("why") && said["why"].is_string() ? said["why"].get<std::string>() : std::string{}};
}

// An hour, four, sixteen, then a day; longer when the server says so.
inline std::int64_t Pause(int failures, long retry_after) {
    return std::clamp<std::int64_t>(retry_after, std::min(kDay, kHour << (2 * std::clamp(failures, 0, 3))), kDay);
}

// Whether the site takes reports in. True: something was asked.
inline bool LookAtSite(const Client& c) {
    const State before = Look(c.folder);
    const std::int64_t now = c.now();
    if (now < before.look && before.look <= now + kDay) return false;
    const auto answer = c.ask(c.server + "/v1/notice.json", nullptr);
    if (!c.may()) return true;
    const auto said = nlohmann::json::parse(answer.body, nullptr, false);
    (void)Change(c.folder, [&](State& state) {
        state.look = now + kLookAgain;
        if (answer.status == 200 && said.is_object() && said.contains("reporting") && said["reporting"].is_boolean())
            state.open = said["reporting"].get<bool>();
        else if (answer.status == 503 && !Read(answer).why.empty()) // (closed, or not open yet)
            state.open = false;
        else // (no answer changes nothing: a console without internet keeps its reports until it has some)
            state.look = now + kHour;
        return true;
    });
    return true;
}

// Sends what may be sent now, one after the other. wanted: the report the player waits for; it goes first, whatever waits were
// agreed on, and *outcome says what became of it. Returns what happened, for the log.
inline std::string Round(const Client& c, const std::string& wanted = {}, Outcome* outcome = nullptr) {
    std::string log;
    if (c.server.empty() || !c.can_send || !c.may()) return log;
    (void)Change(c.folder, [&](State& state) { return Tidy(state, c.now()); });
    (void)LookAtSite(c);
    std::vector<std::string> tried;
    for (std::string first = wanted;; first.clear()) {
        const State state = Look(c.folder);
        const std::int64_t now = c.now();
        if (!c.may()) return log;
        if (!state.open) {
            if (outcome && !first.empty()) outcome->why = "closed";
            return log;
        }
        const Choice choice = ReadChoice(c.folder); // (it may just have changed)
        const auto next = std::find_if(state.queue.begin(), state.queue.end(), [&](const Item& item) {
            if (!first.empty()) return item.id == first;
            return (!item.crash || choice == Choice::yes) && now >= std::max({state.until, item.crash ? state.crash_until : state.report_until, item.after}) &&
                   std::find(tried.begin(), tried.end(), item.id) == tried.end();
        });
        if (next == state.queue.end()) {
            if (first.empty()) return log;
            continue;
        }
        const Item item = *next;
        tried.push_back(item.id);
        const auto answer = c.ask(c.server + (item.crash ? "/v1/crash" : "/v1/report"), &item.body);
        if (!c.may()) return log; // (the launcher closed: not the server's fault. A number that arrived all the same changes nothing twice)
        const Words said = Read(answer);
        const bool taken = answer.status == 200 && said.ok;
        const bool never = !said.why.empty() && (answer.status == 400 || answer.status == 403 || answer.status == 404 || answer.status == 410 ||
                                                 answer.status == 413 || answer.status == 415);
        bool stop = false;
        const bool written = Change(c.folder, [&](State& s) {
            if (taken || never) {
                std::erase_if(s.queue, [&](const Item& one) { return one.id == item.id; });
                s.until = s.failures = 0;
                return true;
            }
            if (answer.status == 429 && said.why == "slow") s.until = now + kMinute, stop = true;
            else if (answer.status == 429 && said.why == "daily")
                (item.crash ? s.crash_until : s.report_until) = now + std::clamp<std::int64_t>(answer.retry_after > 0 ? answer.retry_after : kDay, kMinute, kDay);
            else if (answer.status == 503 && said.why == "entries") {
                for (Item& one : s.queue)
                    if (one.id == item.id) one.after = now + kDay;
            } else if (answer.status == 503 && (said.why == "reports" || said.why == "closed" || said.why == "off")) {
                s.open = false, s.look = now + kLookAgain, s.until = now + kDay, stop = true;
            } else {
                s.until = now + Pause(s.failures, answer.retry_after), s.failures = std::min(s.failures + 1, 10), stop = true;
            }
            return true;
        });
        log += (item.crash ? "crash: " : "report: ") + std::string(taken ? "sent" : never ? "not taken in, dropped" : "waits") + " (HTTP " +
               std::to_string(answer.status) + (said.why.empty() ? "" : " " + said.why) + "); ";
        if (outcome && !first.empty())
            *outcome = {taken, said.shown, taken ? std::string{} : said.why.empty() ? "offline" : said.why, never};
        if (stop || !written) return log; // (a queue that cannot be written would send the same one for ever)
    }
}

} // namespace Eden::GameReports
