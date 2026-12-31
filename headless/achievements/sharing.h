// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's side of the achievements that are not confirmed yet: sends what the game sessions noted
// (sharing_queue.h) and fetches the list of those that are confirmed by now, at most once a day. The server is
// the confirming server (not in this repository). No drawing and no libcurl in here: headless/eglantineps5/achievement_sharing.cpp has the thread and
// the requests, headless/achievement_sharing_check.cpp a made-up server.
//
// What is sent, and all of it:
//   POST <server>/v1/earned
//   {"earned":[{"title":"0400C3F00006E000","id":"report_top_three","rule":"<hash>","build":"<build ID>"}]}
//
// <state>/confirmed.json is the list fetched; achievements.cpp takes it when its version is higher than the app's own.
// <state>/sharing-times.txt: "<last fetch> <not before> <failures in a row>", Unix times.
#pragma once
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "../play_time.h"
#include "sharing_queue.h"

namespace Eden::Achievements::Sharing {

inline constexpr std::size_t kBatch = 20;            // achievements in a request (the confirming server (not in this repository): MOST)
inline constexpr std::size_t kMaxList = 2u << 20;    // achievements.cpp reads up to 4 MiB
inline constexpr std::int64_t kDay = 86400;
inline constexpr std::int64_t kMaxVersion = 1'000'000'000;

inline std::string Body(std::span<const Unlocked> some) {
    nlohmann::ordered_json earned = nlohmann::ordered_json::array();
    for (const Unlocked& u : some) earned.push_back({{"title", u.title}, {"id", u.id}, {"rule", u.rule}, {"build", u.build}});
    return nlohmann::ordered_json{{"earned", std::move(earned)}}.dump();
}

// The version of a list of confirmed ones; 0: it is not one, or anything in it is not as it should be. (An empty "builds"
// would confirm a rule for all of them, so it is refused.)
inline std::int64_t ListVersion(std::string_view text) {
    if (text.size() > kMaxList) return 0;
    const auto root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object()) return 0;
    const auto version = root.find("version"), confirmed = root.find("confirmed");
    if (version == root.end() || !version->is_number_unsigned() || confirmed == root.end() || !confirmed->is_object()) return 0;
    const auto number = version->get<std::uint64_t>();
    if (number < 1 || number > static_cast<std::uint64_t>(kMaxVersion)) return 0;
    const auto hex = [](const nlohmann::json& node) { return node.is_string() && IsHex16(node.get_ref<const std::string&>()); };
    for (const auto& [title, game] : confirmed->items()) {
        if (!IsHex16(title) || !game.is_object()) return 0;
        for (const auto& [id, entry] : game.items()) {
            if (!IsId(id) || !entry.is_object() || !entry.contains("rule") || !hex(entry["rule"])) return 0;
            if (const auto builds = entry.find("builds"); builds != entry.end())
                if (!builds->is_array() || builds->empty() || !std::all_of(builds->begin(), builds->end(), hex)) return 0;
        }
    }
    return static_cast<std::int64_t>(number);
}

inline std::string ReadUpTo(const std::string& path, std::size_t most) {
    std::string text;
    if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
        char part[16384];
        for (std::size_t got; text.size() <= most && (got = std::fread(part, 1, sizeof(part), file)) != 0;) text.append(part, got);
        std::fclose(file);
    }
    return text;
}

struct Times {
    std::int64_t fetched = 0, not_before = 0;
    int failures = 0;
};
inline Times ReadTimes(const std::string& state) {
    Times t;
    if (std::sscanf(ReadUpTo(state + "/sharing-times.txt", 256).c_str(), "%" SCNd64 " %" SCNd64 " %d", &t.fetched, &t.not_before, &t.failures) != 3)
        return {};
    t.failures = std::clamp(t.failures, 0, 10);
    return t;
}
inline void WriteTimes(const std::string& state, const Times& t) {
    char text[80];
    std::snprintf(text, sizeof(text), "%" PRId64 " %" PRId64 " %d\n", t.fetched, t.not_before, t.failures);
    (void)PlayTime::WriteWhole(state + "/sharing-times.txt", text);
}

struct Answer {
    int status = 0; // 0: none came, or not all of it
    long retry_after = 0;
    std::string body;
};
struct Client {
    std::string state, app_list; // Places::state, Places::confirmed
    std::string server;
    std::string mirror = {}; // the list's other address; "": none
    std::function<std::int64_t()> now;
    std::function<bool()> wanted; // the switch
    std::function<bool()> may;    // now: the player knows of it, and the launcher is not about to close
    std::function<Answer(const std::string& url, const std::string* post)> ask; // post: null for a GET
    bool can_send = true; // false: a build without the app's secret (app_signature.h). It fetches the list and sends nothing
};

// One round, for a thread of the launcher. Returns what happened, for the log; "" when nothing was asked of the network.
inline std::string Round(const Client& l) {
    if (l.server.empty()) return {};
    if (!l.wanted()) {
        Forget(l.state); // turned off: what waited is not sent later either
        return {};
    }
    if (!l.may()) return {};
    Times times = ReadTimes(l.state);
    const std::int64_t now = l.now();
    // (A console whose clock was wrong for a while: a time still to come is none.)
    if (times.fetched > now) times.fetched = 0;
    if (times.not_before > now + 2 * kDay) times.not_before = 0;
    if (now < times.not_before) return {};
    if (!l.can_send) Forget(l.state);
    std::string said;
    const auto failed = [&](const char* what, const Answer& answer) {
        if (!l.may()) return said; // (a game is about to start: not the server's fault)
        // An hour, four, sixteen, then a day.
        const std::int64_t wait = std::min(kDay, std::int64_t{3600} << (2 * std::min(times.failures, 3)));
        times.not_before = now + std::clamp<std::int64_t>(answer.retry_after, wait, kDay);
        ++times.failures;
        WriteTimes(l.state, times);
        return said + what + ": HTTP " + std::to_string(answer.status) + ", again later";
    };
    for (auto queue = Queue(l.state); !queue.empty();) {
        const std::vector<Unlocked> some(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(std::min(queue.size(), kBatch)));
        const std::string body = Body(some);
        if (!l.wanted() || !l.may()) return said;
        const Answer answer = l.ask(l.server + "/v1/earned", &body);
        // 400 and 413: it will never take these. Everything else is tried again.
        if (answer.status != 200 && answer.status != 400 && answer.status != 413) return failed("send", answer);
        queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(some.size()));
        std::string left;
        for (const Unlocked& u : queue) left += Line(u);
        if (left.empty()) Forget(l.state);
        else if (!PlayTime::WriteWhole(QueueFile(l.state), left)) return failed("queue", {});
        said += "sent " + std::to_string(some.size()) + " (HTTP " + std::to_string(answer.status) + "); ";
    }
    // Without a game played there is nothing the list could say here.
    struct stat info{};
    if (now - times.fetched >= kDay && ::stat((l.state + "/users").c_str(), &info) == 0 && l.wanted() && l.may()) {
        const auto version_of = [](const Answer& answer) { return answer.status == 200 ? ListVersion(answer.body) : 0; };
        Answer answer = l.ask(l.server + "/v1/confirmed.json", nullptr);
        if (version_of(answer) == 0 && !l.mirror.empty() && l.wanted() && l.may()) {
            Answer other = l.ask(l.mirror + "/v1/confirmed.json", nullptr);
            if (version_of(other) != 0) answer = std::move(other), said += "from the mirror: ";
        }
        const std::int64_t version = version_of(answer);
        if (version == 0) return failed("list", answer);
        const std::int64_t have = std::max(ListVersion(ReadUpTo(l.app_list, kMaxList)), ListVersion(ReadUpTo(l.state + "/confirmed.json", kMaxList)));
        if (version > have && !PlayTime::WriteWhole(l.state + "/confirmed.json", answer.body)) return failed("list not written", answer);
        times.fetched = now;
        said += "list " + std::to_string(version) + (version > have ? " taken" : " is no newer");
    }
    times.not_before = times.failures = 0;
    if (!said.empty()) WriteTimes(l.state, times);
    return said;
}

} // namespace Eden::Achievements::Sharing
