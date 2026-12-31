// SPDX-License-Identifier: GPL-3.0-or-later
// Asking the marketplace: a part of market.h. There are two addresses (market_notice.h): the server, and a mirror of plain files
// with the same paths for all that is only read. A question the server cannot answer goes to the mirror at once, and so do
// the next ones for some minutes. What is sent goes to the server alone.
// The mirror also says which packs only it still has (/v1/extra.json): the server lost them, for it does not say that they were deleted.
// They are shown and can be taken like the others, and the player is told where they are from (Pack::copied).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "sharing.h"

namespace Eden::Achievements::Market {

inline constexpr std::size_t kMostAnswer = 4u << 20; // (the mirror's list of all packs)
inline constexpr std::int64_t kOnMirror = 10 * 60;   // s until the server is tried again

// The packs only the mirror has, as it was last asked: {"packs": [...]}, without those the server says were deleted or hidden. "": none.
struct Extras {
    std::mutex lock;
    std::int64_t until = 0; // not asked again before
    std::string text;
};

struct Client {
    std::string state; // Places::state
    std::string server;
    std::function<std::int64_t()> now;
    std::function<bool()> go_on; // false: the launcher closes, or the player left
    std::function<Sharing::Answer(const std::string& url, const std::string* post)> ask; // post: null for a GET
    std::string mirror = {};     // empty: there is none
    std::shared_ptr<std::atomic<std::int64_t>> mirror_until = std::make_shared<std::atomic<std::int64_t>>(0); // Unix time; one for all of the app's clients
    std::shared_ptr<Extras> extras = {}; // null: the mirror is not asked for them
    bool can_send = true;        // false: neither what was taken nor what was earned is told (as Sharing::Client's)
};

struct Result {
    // empty: it worked. Else the server's word for it (server.js), or "offline", "disk", "pack", "stopped", "notice", "closed", "search", "uncopied"
    std::string why;
    std::string text; // the same in English
    explicit operator bool() const { return why.empty(); }
};

// The server's own words, when it has said something.
inline Result Said(const Sharing::Answer& answer) {
    const auto said = nlohmann::json::parse(answer.body, nullptr, false);
    if (said.is_object() && said.contains("why") && said["why"].is_string() && said.contains("text") && said["text"].is_string())
        return {said["why"].get<std::string>(), said["text"].get<std::string>()};
    return {};
}
inline Result Failed(const Sharing::Answer& answer) {
    if (Result said = Said(answer); !said) return said;
    // (429 without our words: the host says that the day's requests are used up)
    if (answer.status == 429 || answer.status >= 500)
        return {"busy", "The marketplace has had more visitors today than it can serve. It is open again tomorrow. Your packs stay as they are."};
    return {"offline", "The marketplace could not be reached. Your packs stay as they are."};
}
// No answer to the question: none came, the server is busy or closed, or somebody else speaks in its place (its host, a hotel's network).
// "There is no such pack" and "it is hidden" are answers.
inline bool Down(const Sharing::Answer& answer) {
    return answer.status != 200 && (answer.status == 429 || answer.status >= 500 || Said(answer).why.empty());
}

inline bool OnMirror(const Client& c) {
    const std::int64_t rests = c.mirror_until->load() - c.now();
    return !c.mirror.empty() && rests > 0 && rests <= kOnMirror; // (else a clock that was set)
}
inline std::string ExtraPacks(const Client& c) {
    if (!c.extras || c.mirror.empty() || OnMirror(c) || !c.go_on()) return {};
    const std::lock_guard lock(c.extras->lock);
    const std::int64_t now = c.now();
    if (now < c.extras->until && c.extras->until - now <= kOnMirror) return c.extras->text;
    c.extras->until = now + kOnMirror, c.extras->text.clear();
    const Sharing::Answer answer = c.ask(c.mirror + "/v1/extra.json", nullptr);
    auto said = nlohmann::json::parse(answer.status == 200 && answer.body.size() <= kMostAnswer ? answer.body : "", nullptr, false);
    if (!said.is_object() || !said.contains("packs") || !said["packs"].is_array() || said["packs"].empty() || !c.go_on()) return {};
    const Sharing::Answer gone = c.ask(c.server + "/v1/gone.json", nullptr);
    const auto out = nlohmann::json::parse(gone.status == 200 ? gone.body : "", nullptr, false);
    if (!out.is_object() || !out.contains("gone") || !out["gone"].is_array() || !out.contains("hidden") || !out["hidden"].is_array()) return {};
    nlohmann::json left = nlohmann::json::array();
    for (const auto& pack : said["packs"]) {
        if (!pack.is_object() || !pack.contains("code") || !pack["code"].is_string()) continue;
        const auto in = [&](const char* list) { return std::find(out[list].begin(), out[list].end(), pack["code"]) != out[list].end(); };
        if (!in("gone") && !in("hidden")) left.push_back(pack);
    }
    if (!left.empty()) c.extras->text = nlohmann::json{{"packs", std::move(left)}}.dump();
    return c.extras->text;
}
inline bool OnlyInMirror(const Client& c, const std::string& code) {
    const std::string text = ExtraPacks(c);
    const auto said = nlohmann::json::parse(text.empty() ? R"({"packs":[]})" : text);
    return std::any_of(said["packs"].begin(), said["packs"].end(), [&](const auto& pack) { return pack["code"] == code; });
}

// path: "/v1/...". "missing": there is none. "uncopied": the server is away, and the mirror does not have this pack.
// "search": the mirror was asked, which has no search but /v1/all.json.
inline Result Get(const Client& c, const std::string& path, std::string& body) {
    const Result stopped{"stopped", ""};
    const auto from = [&](const std::string& address, const std::string& what) { return c.ask(address + what, nullptr); };
    const auto take = [&](Sharing::Answer& answer) { return body = std::move(answer.body), Result{}; };
    std::atomic<std::int64_t>& until = *c.mirror_until;
    const bool first_mirror = OnMirror(c), pack = path.starts_with("/v1/packs/");
    Sharing::Answer answer;
    if (!first_mirror) {
        if (!c.go_on()) return stopped;
        answer = from(c.server, path);
        if (answer.status == 200) return take(answer);
        if (!c.go_on()) return stopped;
        if (pack && answer.status == 404 && !Down(answer) && OnlyInMirror(c, path.substr(10, path.find('/', 10) - 10)))
            if (Sharing::Answer copied = from(c.mirror, path); copied.status == 200) return take(copied);
        if (!Down(answer) || c.mirror.empty()) return Failed(answer);
    }
    if (!c.go_on()) return stopped;
    const bool search = path.starts_with("/v1/search/");
    Sharing::Answer other = from(c.mirror, search ? "/v1/notice.json" : path);
    // A file that is not there says nothing alone: the whole mirror may be gone.
    const bool there = other.status == 200 || (other.status == 404 && path != "/v1/notice.json" && c.go_on() && from(c.mirror, "/v1/notice.json").status == 200);
    if (!c.go_on()) return stopped;
    if (there) {
        until = first_mirror ? until.load() : c.now() + kOnMirror;
        if (search) return {"search", ""};
        if (other.status == 200) return take(other);
        return pack ? Result{"uncopied", "This pack is not in the copy. Try again when the marketplace answers."} : Result{"missing", "There is no such pack."};
    }
    until = 0;
    if (!first_mirror) return Failed(answer);
    answer = from(c.server, path); // (it may be back)
    if (answer.status == 200) return take(answer);
    return c.go_on() ? Failed(answer) : stopped;
}

inline Result Tell(const Client& c, const std::string& path, const std::string& post, std::string& body) {
    if (!c.go_on()) return {"stopped", ""};
    Sharing::Answer answer = c.ask(c.server + path, &post);
    if (answer.status == 200) return body = std::move(answer.body), Result{};
    if (!c.go_on()) return {"stopped", ""};
    if (!Down(answer) || answer.status == 429) return Failed(answer);
    const Result said = Said(answer);
    return {"closed", said ? "Try again later." : said.text};
}

} // namespace Eden::Achievements::Market
