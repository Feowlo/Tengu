// SPDX-License-Identifier: GPL-3.0-or-later
// The app's side of the marketplace for trophy packs (the marketplace server (not in this repository)): browse, take, update and remove packs, publish one's
// own. No drawing and no libcurl in here: headless/eglantineps5/achievement_market.cpp has the thread and the requests,
// a check beside the server a made-up server. Every function here waits for the network, so none is called from
// the thread that draws. With kServer empty (market_notice.h) nothing is asked. Which of the two addresses is asked: market_ask.h.
//
// <state>/packs, <state> being Places::state:
//   order.txt           a line for each pack taken, the oldest first: "<code> <version> <newest version> <hidden 0 or 1> <changes of its confirmed list>"
//   <code>/pack.json    the pack as it came
//   <code>/<title>.json the list for one game, made from it: what achievements.cpp reads
//   <code>/confirmed.json   its trophies that enough people have earned (the form of <state>/confirmed.json)
//   <code>/slow         its rules took too long with a save of this console: they rest until its next version
//   mine.txt            packs published from this console: "<code> <edit code>". It never leaves the console
//   pending.txt         a pack on its way out: "<SHA-256 of it> <edit code>", so that a lost answer makes no second one
//   agreed.txt          the version of the notice the player has said yes to
//   sharing.txt         trophies earned, for the server (sharing_queue.h). times.txt: as sharing-times.txt (sharing.h)
//
// A pack never takes the place of a list or of another pack: its trophies have IDs of their own ("pack:K7Q2:<id>"), and a new
// version is only told, never taken by itself. They count as not confirmed until 7 people earned them.
#pragma once
#include <map>
#include <mutex>
#include <set>
#include <sys/stat.h>

#include "market_ask.h"
#include "market_notice.h"
#include "market_pack.h"
#include "market_work.h"
#include "sharing.h"

namespace Eden::Achievements::Market {

inline constexpr std::size_t kMostTaken = 40;
// ---- files ----

inline std::string Folder(const std::string& state) { return state + "/packs"; }
inline bool IsCode(std::string_view code) {
    return code.size() == 4 && code.find_first_not_of("23456789BCDFGHJKMNPQRSTVWXZ") == std::string_view::npos;
}

struct Taken {
    std::string code;
    int version = 0, newest = 0; // newest > version: there is an update; 0: it is not in the marketplace any more
    bool hidden = false;         // there, until it has been looked at
    int confirmed = 0;
};
inline std::vector<Taken> TakenPacks(const std::string& state) {
    std::vector<Taken> out;
    const std::string text = Sharing::ReadUpTo(Folder(state) + "/order.txt", 8192);
    for (std::size_t at = 0; at < text.size() && out.size() < kMostTaken;) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        Taken t;
        char code[8] = {};
        int hidden = 0;
        if (std::sscanf(text.substr(at, end - at).c_str(), "%4s %d %d %d %d", code, &t.version, &t.newest, &hidden, &t.confirmed) == 5 && IsCode(code)) {
            t.code = code, t.hidden = hidden != 0;
            if (std::none_of(out.begin(), out.end(), [&](const Taken& other) { return other.code == t.code; })) out.push_back(t);
        }
        at = end + 1;
    }
    return out;
}
// Held while order.txt is read and written anew: the daily round and a page have a thread each.
inline std::mutex& OrderLock() {
    static std::mutex mutex;
    return mutex;
}
inline bool WriteTaken(const std::string& state, const std::vector<Taken>& all) {
    std::string text;
    for (const Taken& t : all) {
        char line[80];
        std::snprintf(line, sizeof(line), "%s %d %d %d %d\n", t.code.c_str(), t.version, t.newest, t.hidden ? 1 : 0, t.confirmed);
        text += line;
    }
    (void)::mkdir(state.c_str(), 0777);
    (void)::mkdir(Folder(state).c_str(), 0777);
    return PlayTime::WriteWhole(Folder(state) + "/order.txt", text);
}
// A pack that was taken, for the player to look at.
inline PackRead TakenPack(const std::string& state, const std::string& code) {
    return ReadPack(Sharing::ReadUpTo(Folder(state) + "/" + code + "/pack.json", kLongestPack));
}
inline std::vector<std::string> TitlesOf(const PackRead& read) {
    std::vector<std::string> titles;
    if (read.why.empty())
        for (const auto& game : read.pack["games"].items()) titles.push_back(game.key());
    return titles;
}

// ---- the notice ----

inline bool Agreed(const std::string& state, int version = kNoticeVersion) {
    return std::atoi(Sharing::ReadUpTo(Folder(state) + "/agreed.txt", 16).c_str()) >= version;
}
inline bool Agree(const std::string& state, int version = kNoticeVersion) {
    (void)::mkdir(state.c_str(), 0777);
    (void)::mkdir(Folder(state).c_str(), 0777);
    return PlayTime::WriteWhole(Folder(state) + "/agreed.txt", std::to_string(version) + "\n");
}

// Nothing is asked before the player has said yes to the notice.
inline Result Ask(const Client& c, const std::string& path, const std::string* post, std::string& body) {
    if (c.server.empty()) return {"off", "There is no marketplace yet."};
    if (!Agreed(c.state)) return {"notice", "Read the notice first."};
    return post ? Tell(c, path, *post, body) : Get(c, path, body);
}
inline Result AskJson(const Client& c, const std::string& path, const std::string* post, nlohmann::json& out) {
    std::string body;
    if (Result r = Ask(c, path, post, body); !r) return r;
    out = body.size() <= kMostAnswer ? nlohmann::json::parse(body, nullptr, false) : nlohmann::json();
    return out.is_object() ? Result{} : Result{"offline", "The marketplace gave no usable answer."};
}

// The notice as it is now: the server's when that is newer than the app's own. For the first opening, where nothing was agreed yet.
struct Notice {
    int version = kNoticeVersion, statement_version = kStatementVersion;
    std::string text{kNotice}, statement{kStatement};
};
inline Notice NoticeOf(const Client& c) {
    Notice out;
    std::string body;
    if (c.server.empty() || !Get(c, "/v1/notice.json", body)) return out;
    const auto said = nlohmann::json::parse(body.size() < 20000 ? body : "", nullptr, false);
    const auto take = [&](const char* number, const char* text, int& version, std::string& to) {
        if (!said.is_object() || !said.contains(number) || !said[number].is_number_integer() || !said.contains(text) || !said[text].is_string()) return;
        if (said[number].get<int>() > version) version = said[number].get<int>(), to = said[text].get<std::string>();
    };
    take("version", "text", out.version, out.text);
    take("publish_version", "publish", out.statement_version, out.statement);
    return out;
}

// ---- browsing ----

struct Pack {
    std::string code, name, about, licence, likes; // likes: an older pack with most of its rules
    std::vector<std::string> games;                // title IDs
    int version = 0, trophies = 0, takes = 0;
    bool ours = false;
    bool copied = false; // only the mirror has it (ExtraPacks)
};
enum class Shelf { popular, fresh, game, search };
inline constexpr std::size_t kMostFound = 100, kMostPacks = 10000;
inline constexpr std::size_t kPage = 20; // of popular and fresh, whose pages go from 1 to 10

inline std::string Escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        char part[4];
        std::snprintf(part, sizeof(part), "%%%02X", static_cast<unsigned char>(c));
        out += Form::Letter(c) || Form::Digit(c) ? std::string(1, c) : std::string(part);
    }
    return out;
}
inline std::vector<Pack> PacksIn(const nlohmann::json& said, std::size_t most) { // (throws when it is no list)
    std::vector<Pack> out;
    for (const auto& one : said.at("packs")) {
        Pack p;
        p.code = one.at("code"), p.name = one.at("name"), p.about = one.at("about"), p.licence = one.at("licence");
        p.version = one.at("version"), p.trophies = one.at("trophies"), p.takes = one.at("takes");
        p.games = one.at("games").get<std::vector<std::string>>();
        p.likes = one.value("likes", ""), p.ours = one.value("ours", false);
        if (IsCode(p.code) && out.size() < most) out.push_back(std::move(p));
    }
    return out;
}
// "#k7q2" -> "K7Q2"; empty: these words are no code.
inline std::string CodeIn(std::string_view words) {
    std::string code;
    for (const char c : words)
        if (c != ' ' && c != '#') code += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    return IsCode(code) ? code : std::string{};
}
// The mirror has no search: all of its packs, and these words looked for in them, as the server does it (each word begins one of the name's).
inline std::vector<Pack> Search(std::vector<Pack> all, const std::string& words) {
    const auto parts = [](std::string_view text) {
        std::vector<std::string> out(1);
        for (const char c : text) {
            if (static_cast<unsigned char>(c) >= 0x80 || Form::Letter(c) || Form::Digit(c)) out.back() += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            else if (!out.back().empty()) out.emplace_back();
        }
        if (out.back().empty()) out.pop_back();
        return out;
    };
    const std::string code = CodeIn(words);
    if (!code.empty() && std::any_of(all.begin(), all.end(), [&](const Pack& p) { return p.code == code; })) {
        std::erase_if(all, [&](const Pack& p) { return p.code != code; });
        return all;
    }
    std::string title = words;
    for (char& c : title)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    const std::vector<std::string> wanted = parts(words);
    std::erase_if(all, [&](const Pack& p) {
        if (std::find(p.games.begin(), p.games.end(), title) != p.games.end()) return false;
        const std::vector<std::string> has = parts(p.name);
        return wanted.empty() || !std::all_of(wanted.begin(), wanted.end(), [&](const std::string& word) {
            return std::any_of(has.begin(), has.end(), [&](const std::string& one) { return one.starts_with(word); });
        });
    });
    std::stable_sort(all.begin(), all.end(), [](const Pack& a, const Pack& b) { return a.takes > b.takes; });
    if (all.size() > kMostFound) all.resize(kMostFound);
    return all;
}
// what: the title ID of a game, or the words that are searched.
inline Result Browse(const Client& c, Shelf shelf, const std::string& what, int page, std::vector<Pack>& out) {
    out.clear();
    std::string path = "/v1/";
    if (shelf == Shelf::popular || shelf == Shelf::fresh)
        path += std::string(shelf == Shelf::popular ? "popular/" : "new/") + std::to_string(std::clamp(page, 1, 10));
    else path += std::string(shelf == Shelf::game ? "game/" : "search/") + Escaped(std::string_view(what).substr(0, 60));
    nlohmann::json said;
    Result r = AskJson(c, path + ".json", nullptr, said);
    const bool all = r.why == "search"; // (market_ask.h: the mirror has none)
    if (all) r = AskJson(c, "/v1/all.json", nullptr, said);
    const bool none = r.why == "missing"; // no packs for this game, or no such page
    if (!none && !r) return r;
    try {
        if (!none) out = PacksIn(said, all ? kMostPacks : kMostFound);
        if (all) out = Search(std::move(out), what);
        // At the end of a list those that only the mirror still has.
        const std::string text = page <= 1 || shelf == Shelf::game || shelf == Shelf::search ? ExtraPacks(c) : std::string{};
        std::vector<Pack> more = text.empty() ? std::vector<Pack>{} : PacksIn(nlohmann::json::parse(text), kMostFound);
        if (shelf == Shelf::search) more = Search(std::move(more), what);
        for (Pack& pack : more) {
            if (shelf == Shelf::game && std::find(pack.games.begin(), pack.games.end(), what) == pack.games.end()) continue;
            if (std::any_of(out.begin(), out.end(), [&](const Pack& one) { return one.code == pack.code; })) continue;
            pack.copied = true, out.push_back(std::move(pack));
        }
    } catch (const nlohmann::json::exception&) {
        out.clear();
        return {"offline", "The marketplace gave no usable answer."};
    }
    return {};
}

// A pack to look at before it is taken: nothing is written.
struct Offer {
    std::string code, text;
    PackRead read;
};
inline Result Fetch(const Client& c, const std::string& code, int version, Offer& out) {
    out = {code, {}, {}};
    if (!IsCode(code)) return {"missing", "There is no such pack."};
    if (Result r = Ask(c, "/v1/packs/" + code + "/" + std::to_string(version) + ".json", nullptr, out.text); !r) return r;
    out.read = ReadPack(out.text);
    if (out.read.why.empty() && out.read.pack["version"] != version) out.read.why = "pack: another version";
    return out.read.why.empty() ? Result{} : Result{"pack", "The app does not take this pack: " + out.read.why};
}

// What an update changes, for the player to see before it is taken.
struct Changes {
    std::vector<std::string> added, removed, changed; // names of trophies; changed: their rule
};
inline Changes Compare(const PackRead& old, const PackRead& next) {
    const auto all = [](const PackRead& read) {
        std::map<std::string, std::pair<std::string, std::string>> out;
        if (read.why.empty())
            for (const auto& [title, game] : read.pack["games"].items())
                for (const Json& one : game["achievements"]) out[title + one["id"].get<std::string>()] = {one["name"], one["rule"].dump()};
        return out;
    };
    const auto before = all(old), after = all(next);
    Changes out;
    for (const auto& [id, one] : after) {
        const auto had = before.find(id);
        if (had == before.end()) out.added.push_back(one.first);
        else if (had->second.second != one.second) out.changed.push_back(one.first);
    }
    for (const auto& [id, one] : before)
        if (!after.contains(id)) out.removed.push_back(one.first);
    return out;
}

// ---- taking ----

// Into the player's folder: a new one, or another version of one that is there. The list of what is taken is written last, so
// a pack that is half there is not read. An update leaves what was earned.
inline Result Take(const Client& c, const Offer& offer) {
    if (!offer.read.why.empty() || !IsCode(offer.code)) return {"pack", "This is not a pack."};
    std::unique_lock lock(OrderLock());
    std::vector<Taken> all = TakenPacks(c.state);
    auto place = std::find_if(all.begin(), all.end(), [&](const Taken& t) { return t.code == offer.code; });
    const bool fresh = place == all.end();
    if (fresh && all.size() >= kMostTaken) return {"full", "You have " + std::to_string(kMostTaken) + " packs. Remove one first."};
    if (fresh && !WriteTaken(c.state, all)) return {"disk", "It could not be written."};
    const std::string folder = Folder(c.state) + "/" + offer.code;
    (void)::mkdir(folder.c_str(), 0777);
    const std::vector<std::string> old = fresh ? std::vector<std::string>{} : TitlesOf(TakenPack(c.state, offer.code)), titles = TitlesOf(offer.read);
    for (const std::string& title : titles)
        if (!PlayTime::WriteWhole(folder + "/" + title + ".json", GameList(offer.read.pack, title))) return {"disk", "It could not be written."};
    if (!PlayTime::WriteWhole(folder + "/pack.json", offer.text)) return {"disk", "It could not be written."};
    for (const std::string& title : old)
        if (std::find(titles.begin(), titles.end(), title) == titles.end()) (void)::unlink((folder + "/" + title + ".json").c_str());
    (void)::unlink((folder + "/slow").c_str());
    const int version = offer.read.pack["version"];
    if (fresh) place = all.insert(all.end(), Taken{offer.code, version, version, false, 0});
    else place->version = version, place->newest = std::max(place->newest, version);
    if (!WriteTaken(c.state, all)) return {"disk", "It could not be written."};
    lock.unlock();
    if (fresh && c.can_send && c.mirror_until->load() <= c.now()) { // (counted, unless the server is known to be away; whether that works is nothing to the player)
        const std::string body = "{\"code\":\"" + offer.code + "\"}";
        std::string said;
        (void)Ask(c, "/v1/taken", &body, said);
    }
    return {};
}

// What was earned with it stays in the player's records, and shows again when the pack is taken again.
inline Result Remove(const std::string& state, const std::string& code) {
    std::lock_guard lock(OrderLock());
    std::vector<Taken> all = TakenPacks(state);
    if (std::erase_if(all, [&](const Taken& t) { return t.code == code; }) == 0) return {"missing", "You do not have this pack."};
    const std::vector<std::string> titles = TitlesOf(TakenPack(state, code));
    if (!WriteTaken(state, all)) return {"disk", "It could not be written."};
    const std::string folder = Folder(state) + "/" + code + "/";
    for (const std::string& title : titles) (void)::unlink((folder + title + ".json").c_str());
    for (const char* name : {"pack.json", "confirmed.json", "slow"}) (void)::unlink((folder + name).c_str());
    (void)::rmdir(folder.c_str());
    return {};
}

enum class Reason { name, offensive, wrong, rights };
inline Result Report(const Client& c, const std::string& code, Reason reason) {
    static constexpr const char* names[] = {"name", "offensive", "wrong", "rights"};
    if (!IsCode(code)) return {"missing", "There is no such pack."};
    std::string body = "{\"code\":\"" + code + "\",\"reason\":\"" + names[static_cast<std::size_t>(reason)] + "\"}", said;
    const std::string work = DoWork(Work::report, body, c.go_on);
    if (work.empty()) return {"stopped", ""};
    body = work + "\n" + body;
    return Ask(c, "/v1/report", &body, said);
}

// ---- publishing ----

struct Mine {
    std::string code, edit_code;
};
inline std::vector<Mine> MyPacks(const std::string& state) {
    std::vector<Mine> out;
    const std::string text = Sharing::ReadUpTo(Folder(state) + "/mine.txt", 65536);
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        if (end - at > 5 && IsCode(std::string_view(text).substr(at, 4)) && !EditCode(std::string_view(text).substr(at + 5, end - at - 5)).empty())
            out.push_back({text.substr(at, 4), text.substr(at + 5, end - at - 5)});
        at = end + 1;
    }
    return out;
}
inline bool WriteSecret(const std::string& path, const std::string& text) {
    const bool ok = PlayTime::WriteWhole(path, text);
    (void)::chmod(path.c_str(), 0600);
    return ok;
}
inline bool KeepMine(const std::string& state, std::vector<Mine> all) {
    std::string text;
    for (const Mine& one : all) text += one.code + " " + one.edit_code + "\n";
    return WriteSecret(Folder(state) + "/mine.txt", text);
}

struct Published {
    std::string code, edit_code, likes; // edit_code: to be shown once, with the words that nobody can give it again
    int version = 0;
    bool kept = true; // false: it could not be written down here. The player has to keep it
};
// statement: the version of the publisher's statement the player has just said yes to. text: from CleanPack, with the version
// 1 or, for a pack that is there (`code`), its next one.
inline Result Send(const Client& c, const std::string& text, int statement, const std::string& code, const std::string& edit_code, Published& out) {
    if (const PackRead read = ReadPack(text); !read.why.empty()) return {"pack", read.why};
    const std::string work = DoWork(code.empty() ? Work::publish : Work::change, text, c.go_on);
    if (work.empty()) return {"stopped", ""};
    const std::string body = EditKey(edit_code) + " " + std::to_string(statement) + " " + work + "\n" + text;
    nlohmann::json said;
    if (Result r = AskJson(c, code.empty() ? "/v1/publish" : "/v1/packs/" + code + "/change", &body, said); !r) {
        if (r.why == "closed") r.text = "Publishing is closed at the moment. Your pack stays on this console. " + r.text;
        return r;
    }
    out = {};
    if (said.contains("code") && said["code"].is_string()) out.code = said["code"].get<std::string>();
    if (said.contains("version") && said["version"].is_number_integer()) out.version = said["version"].get<int>();
    if (said.contains("likes") && said["likes"].is_string()) out.likes = said["likes"].get<std::string>();
    out.edit_code = edit_code;
    return IsCode(out.code) ? Result{} : Result{"offline", "The marketplace gave no usable answer."};
}
inline Result Publish(const Client& c, const std::string& text, int statement, Published& out) {
    const std::string pending = Folder(c.state) + "/pending.txt", hash = HexOf(Sha256(text)), had = Sharing::ReadUpTo(pending, 256);
    std::string edit_code;
    if (had.size() > 65 && had.substr(0, 64) == hash) edit_code = had.substr(65, had.find('\n') - 65);
    if (EditCode(edit_code).empty()) edit_code = NewEditCode();
    if (edit_code.empty()) return {"disk", "The console gave no random number."};
    (void)::mkdir(Folder(c.state).c_str(), 0777);
    if (!WriteSecret(pending, hash + " " + edit_code + "\n")) return {"disk", "It could not be written."};
    if (Result r = Send(c, text, statement, {}, edit_code, out); !r) return r;
    std::vector<Mine> all = MyPacks(c.state);
    std::erase_if(all, [&](const Mine& one) { return one.code == out.code; });
    all.push_back({out.code, edit_code});
    out.kept = KeepMine(c.state, std::move(all));
    if (out.kept) (void)::unlink(pending.c_str());
    return {};
}
inline Result Change(const Client& c, const Mine& mine, const std::string& text, int statement, Published& out) {
    if (!IsCode(mine.code) || EditCode(mine.edit_code).empty()) return {"code", "This is not an edit code. It has 20 letters and digits."};
    return Send(c, text, statement, mine.code, mine.edit_code, out);
}
inline Result Delete(const Client& c, const Mine& mine) {
    if (!IsCode(mine.code) || EditCode(mine.edit_code).empty()) return {"code", "This is not an edit code. It has 20 letters and digits."};
    const std::string body = EditKey(mine.edit_code);
    std::string said;
    if (Result r = Ask(c, "/v1/packs/" + mine.code + "/delete", &body, said); !r) return r;
    std::vector<Mine> all = MyPacks(c.state);
    if (std::erase_if(all, [&](const Mine& one) { return one.code == mine.code; })) (void)KeepMine(c.state, std::move(all));
    return {};
}

// ---- once a day, for who has packs ----

// Sends what was earned with packs (share: the player's switch), asks whether there are new versions and what is confirmed by
// now. Returns what happened, for the log.
inline std::string Round(const Client& c, bool share) {
    if (c.server.empty() || !Agreed(c.state) || !c.go_on()) return {};
    const std::string folder = Folder(c.state);
    if (!share || !c.can_send) Sharing::Forget(folder);
    std::vector<Taken> all = TakenPacks(c.state);
    if (all.empty()) return {};
    Sharing::Times times = Sharing::ReadTimes(folder);
    const std::int64_t now = c.now();
    if (times.fetched > now) times.fetched = 0; // (as in Sharing::Round)
    if (times.not_before > now + 2 * Sharing::kDay) times.not_before = 0;
    if (now < times.not_before) return {};
    std::string said;
    const auto later = [&](const Result& r) {
        if (r.why == "stopped") return said;
        times.not_before = now + std::min(Sharing::kDay, std::int64_t{3600} << (2 * std::min(times.failures, 3)));
        ++times.failures;
        Sharing::WriteTimes(folder, times);
        return said + r.why + ", again later";
    };
    // What is sent goes to the server alone. It waits for it, but not for ever: a server that is gone for good gets nothing.
    Result unsent;
    for (auto queue = Sharing::Queue(folder); !queue.empty() && unsent;) {
        const std::size_t count = std::min(queue.size(), Sharing::kBatch);
        nlohmann::ordered_json earned = nlohmann::ordered_json::array();
        for (std::size_t i = 0; i < count; ++i) // "pack:K7Q2:<id>"
            if (const auto& u = queue[i]; u.id.size() > 10 && u.id.starts_with("pack:"))
                earned.push_back({{"pack", u.id.substr(5, 4)}, {"title", u.title}, {"id", u.id.substr(10)}, {"rule", u.rule}, {"build", u.build}});
        const std::string body = nlohmann::ordered_json{{"earned", std::move(earned)}}.dump();
        std::string answer;
        unsent = Ask(c, "/v1/earned", &body, answer);
        if (unsent.why == "form") unsent = {};
        if (!unsent) {
            if (times.failures >= 10) Sharing::Forget(folder);
            break;
        }
        queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(count));
        std::string left;
        for (const auto& u : queue) left += Sharing::Line(u);
        if (left.empty()) Sharing::Forget(folder);
        else if (!PlayTime::WriteWhole(Sharing::QueueFile(folder), left)) return later({"disk", ""});
        said += "sent " + std::to_string(count) + "; ";
    }
    if (unsent.why == "stopped") return said;
    if (now - times.fetched >= Sharing::kDay) {
        nlohmann::json state;
        if (const Result r = AskJson(c, "/v1/state.json", nullptr, state); !r) return later(r);
        const auto packs = state.find("packs");
        if (packs == state.end() || !packs->is_object()) return later({"offline", ""});
        for (Taken& t : all) {
            const auto at = packs->find(t.code);
            if (at == packs->end()) {
                if (OnlyInMirror(c, t.code)) continue; // (the server lost it: nothing changes)
                t.newest = 0, t.hidden = false; // (gone. The player keeps it)
                continue;
            }
            if (!at->is_array() || at->size() != 3 || !std::all_of(at->begin(), at->end(), [](const auto& v) { return v.is_number_unsigned() && v < 1'000'000'000; }))
                return later({"offline", ""});
            const int confirmed = (*at)[1];
            t.newest = (*at)[0], t.hidden = (*at)[2] != 0;
            if (confirmed == t.confirmed) continue;
            std::string list;
            if (const Result r = Ask(c, "/v1/packs/" + t.code + "/confirmed.json", nullptr, list); !r) return later(r);
            if (Sharing::ListVersion(list) == 0 || !PlayTime::WriteWhole(folder + "/" + t.code + "/confirmed.json", list)) return later({"offline", ""});
            t.confirmed = confirmed;
        }
        // (One that was taken or removed meanwhile, in the menu, is left as it is now.)
        std::lock_guard lock(OrderLock());
        std::vector<Taken> current = TakenPacks(c.state);
        for (Taken& t : current)
            for (const Taken& known : all)
                if (known.code == t.code) t.newest = known.newest && known.newest < t.version ? t.version : known.newest, t.hidden = known.hidden, t.confirmed = known.confirmed;
        if (!WriteTaken(c.state, current)) return later({"disk", ""});
        times.fetched = now;
        said += "looked after " + std::to_string(current.size()) + " packs";
    }
    if (!unsent) return later(unsent);
    times.not_before = times.failures = 0;
    if (!said.empty()) Sharing::WriteTimes(folder, times);
    return said;
}

} // namespace Eden::Achievements::Market
