// SPDX-License-Identifier: GPL-3.0-or-later
// What the marketplace's pages show, put together from market.h: a pack with its trophies and what an update changes, the packs that are
// here, those published from here, and the files a player can publish. No drawing; every function waits for the disk or
// the network, so none is called from the thread that draws (headless/eglantineps5/pack_desk.cpp has the thread).
#pragma once
#include <dirent.h>

#include "market.h"

namespace Eden::Achievements::Market {

struct Trophy {
    std::string name, about, tier; // tier as achievements.cpp gives it: "bronze".."platinum"
    bool hidden = false;
};
struct GameOf {
    std::string title, name; // name: the pack's for it, may be empty
    std::vector<Trophy> trophies;
};
struct Card {
    Pack pack;            // takes -1: not known (read from here)
    int here = 0;         // the version that was taken, 0: none
    int newest = 0;       // there: a higher one than `here` is an update
    bool hidden = false;  // in the marketplace, until somebody has looked at it
    bool gone = false;    // not in the marketplace any more
    bool mine = false;    // published from this console
};

inline std::string CreditsOf(const Json& pack) { return pack.value("credits", ""); }
inline Pack Head(const std::string& code, const PackRead& read) {
    Pack p;
    p.code = code, p.name = read.pack.value("name", ""), p.about = read.pack.value("about", ""), p.licence = read.pack.value("licence", "");
    p.version = read.pack.value("version", 0), p.trophies = read.trophies, p.takes = -1;
    for (const auto& game : read.pack["games"].items()) p.games.push_back(game.key());
    return p;
}
inline std::vector<GameOf> GamesOf(const PackRead& read) {
    std::vector<GameOf> out;
    for (const auto& [title, game] : read.pack["games"].items()) {
        GameOf one{title, game.value("name", ""), {}};
        for (const Json& a : game["achievements"]) {
            const int points = a["points"];
            // (a pack has no platinum of its own; without a tier the points say it, as in Tier of achievements.cpp)
            const std::string tier = a.value("tier", points <= 10 ? "bronze" : points <= 25 ? "silver" : points <= 50 ? "gold" : "platinum");
            one.trophies.push_back({a["name"], a["desc"], tier, a.value("hidden", false)});
        }
        out.push_back(std::move(one));
    }
    return out;
}

// What is known here of a pack of the marketplace's lists.
inline Card CardOf(const std::string& state, Pack pack) {
    Card card;
    card.newest = pack.version;
    for (const Taken& t : TakenPacks(state))
        if (t.code == pack.code) card.here = t.version, card.newest = std::max(card.newest, t.newest), card.hidden = t.hidden;
    for (const Mine& m : MyPacks(state)) card.mine = card.mine || m.code == pack.code;
    card.pack = std::move(pack);
    return card;
}

// The packs that were taken, the newest first. Reads the disk only.
inline std::vector<Card> Installed(const std::string& state) {
    std::vector<Card> out;
    for (const Taken& t : TakenPacks(state)) {
        const PackRead read = TakenPack(state, t.code);
        Card card = CardOf(state, read.why.empty() ? Head(t.code, read) : Pack{});
        card.pack.code = t.code, card.here = t.version, card.newest = t.newest, card.hidden = t.hidden, card.gone = t.newest == 0;
        out.insert(out.begin(), std::move(card));
    }
    return out;
}

// Those published from here. What the marketplace says of them; offline only their codes are known.
inline Result Own(const Client& c, std::vector<Card>& out) {
    out.clear();
    const std::vector<Mine> mine = MyPacks(c.state);
    if (mine.empty()) return {};
    nlohmann::json state;
    const Result r = AskJson(c, "/v1/state.json", nullptr, state);
    if (r.why == "stopped") return r;
    const auto packs = state.is_object() ? state.find("packs") : state.end();
    for (const Mine& m : mine) {
        Card card;
        card.pack.code = m.code, card.pack.takes = -1, card.mine = true;
        if (r && packs != state.end() && packs->is_object()) {
            const auto at = packs->find(m.code);
            card.gone = at == packs->end();
            if (!card.gone && at->is_array() && at->size() == 3 && (*at)[0].is_number_integer() && (*at)[2].is_number_integer())
                card.newest = (*at)[0].get<int>(), card.hidden = (*at)[2].get<int>() != 0;
            std::vector<Pack> found;
            if (!card.gone && !card.hidden && Browse(c, Shelf::search, m.code, 1, found) && found.size() == 1 && found[0].code == m.code)
                card = CardOf(c.state, std::move(found[0]));
        }
        card.mine = true;
        out.insert(out.begin(), std::move(card));
    }
    return r;
}

struct Look {
    Card card;
    std::string credits;
    std::vector<GameOf> games;
    Offer offer;     // to take, when there is something to take
    Changes changes; // of an update
};
// The whole of a pack: the one that can be taken, or the one that is here when there is no newer one (or no network).
inline Result LookAt(const Client& c, const Pack& pack, Look& out) {
    out = {};
    out.card = CardOf(c.state, pack);
    Card& card = out.card;
    const PackRead here = card.here ? TakenPack(c.state, pack.code) : PackRead{"none", {}, 0};
    const bool update = card.here && card.newest > card.here;
    Result r;
    if (!card.here || update || !here.why.empty()) r = Fetch(c, pack.code, card.newest, out.offer);
    const bool offered = out.offer.read.why.empty() && !out.offer.text.empty() && r;
    if (!offered && !here.why.empty()) return r ? Result{"missing", "There is no such pack."} : r;
    const PackRead& shown = offered ? out.offer.read : here;
    if (offered && here.why.empty()) out.changes = Compare(here, out.offer.read);
    if (!offered) out.offer = {};
    Pack head = Head(pack.code, shown);
    head.takes = pack.takes, head.likes = pack.likes, head.ours = pack.ours;
    card.pack = std::move(head);
    out.credits = CreditsOf(shown.pack);
    out.games = GamesOf(shown);
    return {};
}

// ---- a player's files ----

struct Draft {
    std::string file, name, why; // why: it cannot be published as it is
    int trophies = 0, left = 0;  // left: trophies whose rule no pack may have, and that stay out of it
    std::vector<std::string> games;
};
inline std::string Raw(const std::string& folder, const std::string& file) { return Sharing::ReadUpTo(folder + "/" + file, 1u << 20); }
// The pack made of a file: with this name (empty: its own) and version.
inline PackCleaned Cleaned(const std::string& folder, const std::string& file, int version, const std::string& name) {
    return CleanPack(Raw(folder, file), version, name);
}
inline Draft DraftOf(const std::string& folder, const std::string& file, const std::string& name) {
    Draft out{file, name, {}, 0, 0, {}};
    const PackCleaned cleaned = Cleaned(folder, file, 1, name);
    if (!cleaned.why.empty()) return out.why = cleaned.why, out;
    out.left = static_cast<int>(cleaned.left.size());
    const Json raw = Json::parse(cleaned.text, nullptr, false);
    if (raw.is_object() && raw.contains("name") && raw["name"].is_string()) out.name = raw["name"];
    // (without a name it is looked at with one: the player is asked for it)
    const PackRead read = ReadPack(out.name.empty() ? Cleaned(folder, file, 1, "A name").text : cleaned.text);
    out.why = read.why, out.trophies = read.trophies;
    if (read.why.empty())
        for (const auto& game : read.pack["games"].items()) out.games.push_back(game.key());
    return out;
}
inline std::vector<Draft> Drafts(const std::string& folder) {
    std::vector<std::string> files;
    (void)::mkdir(folder.c_str(), 0777);
    if (DIR* const dir = ::opendir(folder.c_str())) {
        while (const dirent* const entry = ::readdir(dir))
            if (const std::string name = entry->d_name; name.size() > 5 && name[0] != '.' && name.ends_with(".json") && files.size() < 64) files.push_back(name);
        ::closedir(dir);
    }
    std::sort(files.begin(), files.end());
    std::vector<Draft> out;
    for (const std::string& file : files) out.push_back(DraftOf(folder, file, {}));
    return out;
}
// code: empty for a new pack, else one of MyPacks, whose next version this becomes.
inline Result Bring(const Client& c, const std::string& folder, const std::string& file, const std::string& name, const std::string& code, int statement, Published& out) {
    int version = 1;
    Mine mine;
    if (!code.empty()) {
        for (const Mine& m : MyPacks(c.state))
            if (m.code == code) mine = m;
        nlohmann::json state;
        if (Result r = AskJson(c, "/v1/state.json", nullptr, state); !r) return r;
        const auto packs = state.find("packs");
        if (packs == state.end() || !packs->contains(code)) return {"missing", "There is no such pack."};
        const auto& at = (*packs)[code];
        if (!at.is_array() || at.empty() || !at[0].is_number_integer()) return {"offline", "The marketplace gave no usable answer."};
        version = at[0].get<int>() + 1;
    }
    const PackCleaned cleaned = Cleaned(folder, file, version, name);
    if (!cleaned.why.empty()) return {"pack", cleaned.why};
    return code.empty() ? Publish(c, cleaned.text, statement, out) : Change(c, mine, cleaned.text, statement, out);
}

} // namespace Eden::Achievements::Market
