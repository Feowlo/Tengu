// SPDX-License-Identifier: GPL-3.0-or-later
// See achievements.h. What is kept of a save is in state_file.h, how a save is read in save_files.h.
#include "trophynx_std.h"

#include "achievements.h"
#include "aside.h"
#include "sharing_queue.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

namespace TrophyNx {
#include "cJSON.h"
#include "history.h"
#include "rules.h"
#include "save_formats.h"
#include "sha256.h"
} // namespace TrophyNx
#include "engine_files.h"
#include "gamedata_view.h"
#include "report_rules.h"
#include "blackboard_view.h"
#include "save_files.h"
#include "save_lines.h"
#include "state_file.h"
#include "value_track.h"

namespace Eden::Achievements {
namespace {
using namespace TrophyNx; // (its Achievement, Game, Rule...; what this file needs of its own has other names)

constexpr std::size_t kMaxReport = 64u << 10;
constexpr std::size_t kMaxReports = 256; // waiting

// The list of a game in a folder: the file's name is a title ID, of any version of the game (TrophyNX's list for
// DRAGON BALL Z: KAKAROT is named after the update).
std::string FindList(const std::string& folder, std::uint64_t title, std::string_view ending = ".json") {
    if (folder.empty() || title == 0) return {};
    struct stat info{};
    const std::string exact = folder + "/" + Hex(BaseTitle(title)) + std::string(ending);
    if (::stat(exact.c_str(), &info) == 0) return exact;
    for (const std::string& name : listDir(folder)) {
        if (name.size() != 16 + ending.size() || name.compare(16, ending.size(), ending) != 0 ||
            name.find_first_not_of("0123456789ABCDEFabcdef") < 16)
            continue;
        if (BaseTitle(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16)) == BaseTitle(title)) return folder + "/" + name;
    }
    return {};
}

// ---- lists ----

struct Watched {
    Achievement ach;
    Source source = Source::none;
    const char* origin = "trophynx";
    ReportRule report;
    std::vector<mem::MemRule> memory; // for the running build: any of them is enough
    std::vector<Counter> counters;    // the same, as they are looked at
    std::string rule_hash, list_hash;
    std::string why_not;
    bool unverified = false;
    double unit_seconds = 0;
    std::string confirmed_rule; // in confirmed.json, for these builds (none: all)
    std::vector<std::string> confirmed_builds;
    bool Confirmed(const std::string& rule, const std::string& build) const {
        return !unverified || (!confirmed_rule.empty() && confirmed_rule == rule &&
                               (confirmed_builds.empty() || std::find(confirmed_builds.begin(), confirmed_builds.end(), build.substr(0, 16)) != confirmed_builds.end()));
    }
};

struct Lists : ListFacts {
    std::string reads;              // what `def` says of the save, as text: another list with the same can be read beside it
    std::vector<std::string> packs; // the player's, by their codes, and their hashes (pack_lists.h)
    std::string packs_sha256;
    GameDef def; // TrophyNX's, for its reader and save files; its achievements are in `all`
    GameData::Fields gamedata; // of `def`: the save's typed values, read as JSON (gamedata_view.h)
    Blackboard::Fields blackboard; // the same for an exploration game's saves (blackboard_view.h)
    std::vector<Watched> all;
    // The save is encrypted, and what opens it is not known.
    bool NoKey(const Places& places) const {
        struct stat info{};
        return !def.keyFile.empty() && ::stat((places.state + "/keys/" + def.keyFile).c_str(), &info) != 0;
    }
    bool Has(const std::string& id) const {
        return std::any_of(all.begin(), all.end(), [&](const Watched& w) { return w.ach.id == id; });
    }
};

enum class Kind { trophynx, own, draft, pack };

bool ParseGameData(const cJSON* node, GameData::Fields& out) {
    const cJSON* entry = nullptr;
    cJSON_ArrayForEach(entry, node) {
        const std::string name = entry->string ? entry->string : "";
        if (name.empty() || name.find_first_of("\"\\/[]") != std::string::npos || !cJSON_IsString(entry) || out.size() >= GameData::kMaxFields ||
            !GameData::ParseField(name, entry->valuestring, murmur3str, out[name]))
            return false;
    }
    return true;
}

constexpr const char* kOtherBuild = "not available on this game version";

// prefix: of the IDs of a player's pack.
bool AddList(const std::string& path, Kind kind, const std::string& build, Lists& out, const std::string& prefix = {}) {
    const bool pack = kind == Kind::pack, own = kind == Kind::own || pack, draft = kind == Kind::draft; // (a pack has the form of ours)
    std::string text;
    if (path.empty() || !ReadText(path, text)) return false;
    const Json root{cJSON_Parse(text.c_str())};
    GameDef def;
    std::string errors;
    if (!root || !parseGameDef(text.c_str(), def, errors)) {
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS list=%s not usable: %s\n", path.c_str(), errors.c_str());
        return false;
    }
    GameData::Fields gamedata;
    if (own && !ParseGameData(Get(root.root, "gamedata"), gamedata)) {
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS list=%s not usable: gamedata\n", path.c_str());
        return false;
    }
    Blackboard::Fields blackboard;
    if (own && !Blackboard::ParseFields(Get(root.root, "blackboard"), blackboard)) {
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS list=%s not usable: blackboard\n", path.c_str());
        return false;
    }
    const std::string sha = sha256Hex(text.data(), text.size());
    if (pack) out.packs_sha256 += sha;
    else (own ? out.own_sha256 : draft ? out.memory_sha256 : out.sha256) = sha;
    if (out.name.empty()) out.name = def.name;
    const std::string reads = ReadsOf(root.root);
    const bool other_reader = pack && !out.def.reader.empty() && out.reads != reads;
    const cJSON* entry = nullptr;
    cJSON_ArrayForEach(entry, Get(root.root, "achievements")) {
        const cJSON* rule = Get(entry, "rule");
        const std::string id = Text(entry, "id");
        if (id.empty() || !cJSON_IsObject(rule) || out.Has(prefix + id)) continue;
        Watched w;
        w.origin = pack ? "pack" : own ? "eglantineps5" : draft ? "trophynx-draft" : "trophynx";
        // TrophyNX's save rules are taken as proven. Ours are once "confirmed" is true there: what they need was seen in a
        // save or a report of our own, and "evidence" says where.
        w.unverified = pack || (own ? !cJSON_IsTrue(Get(entry, "confirmed")) : Get(entry, "_draft") != nullptr);
        w.unit_seconds = own ? Number(entry, "unit_seconds") : 0;
        w.rule_hash = Fnv(Print(rule));
        w.list_hash = sha.substr(0, 16);
        const auto parsed = std::find_if(def.achs.begin(), def.achs.end(), [&](const Achievement& a) { return a.id == id; });
        if (parsed != def.achs.end()) {
            w.ach = *parsed;
            // "The list holds X" ([=X] at the path's end) as a flag takes X itself for its value, and an X of 0 (the first
            // of a hand-drawn action game's) would never be enough: whether it is there is what is asked.
            Rule& r = w.ach.rule;
            if (const std::string path = r.paths.size() == 1 ? r.paths[0] : ""; r.type == RuleType::Flag && r.target <= 1 && !r.hasEqualsStr) {
                const std::size_t at = path.rfind("[=");
                if (at != std::string::npos && path.find(']', at) == path.size() - 1) {
                    r.hasEqualsStr = true;
                    r.equalsStr = path.substr(at + 2, path.size() - at - 3);
                }
            }
            if (r.type == RuleType::Memory) {
                w.source = Source::memory;
                w.ach.rule.showProgress = r.target > 1 && r.mem.all.size() == 1 && r.mem.all[0].cmp == mem::Cmp::Ge;
                if (std::any_of(r.mem.all.begin(), r.mem.all.end(), [](const auto& c) { return c.change != mem::Change::None; }))
                    w.why_not = "this kind of rule is not used here";
                else if (r.mem.covers(build)) w.memory.push_back(r.mem);
                else if (!build.empty()) w.why_not = kOtherBuild;
            } else if (saveUnlocks(w.ach.rule)) {
                w.source = Source::save;
                if (def.reader.empty() || def.saveFiles.empty()) w.why_not = "the list names no save to read";
                // (an older racing game: "17 false unlocks" with the current version, TrophyNX does not read it either)
                else if (!def.closeScan) w.why_not = "the list does not fit the current version of the game";
            } else {
                w.source = Source::playtime;
                switch (w.ach.rule.type) {
                case RuleType::PlaytimeHours: case RuleType::Launches: case RuleType::DaysPlayed: case RuleType::StreakDays:
                case RuleType::ComebackDays: case RuleType::WeekendDays: case RuleType::WeekdaysCovered:
                case RuleType::SpanDays: case RuleType::Screenshots: break;
                default: w.why_not = "this kind of rule is not used here"; break;
                }
            }
        } else {
            w.ach.id = id;
            w.ach.name = Text(entry, "name");
            w.ach.desc = Text(entry, "desc");
            w.ach.points = static_cast<int>(std::clamp(Number(entry, "points", 10), 0.0, 1000.0));
            w.ach.hidden = cJSON_IsTrue(Get(entry, "hidden"));
            w.ach.tier = Text(entry, "tier");
            w.ach.rule.target = Number(rule, "target", 1);
            w.ach.rule.showProgress = w.ach.rule.target > 1;
            if (Text(rule, "type") == "report") {
                w.source = Source::report;
                if (!ParseReport(rule, w.report) || w.ach.rule.target < 1) w.why_not = "its rule is not complete";
            } else {
                w.why_not = "this kind of rule is not used here";
            }
        }
        if (pack && w.source != Source::save) continue;
        if (other_reader && w.why_not.empty()) w.why_not = "another list of this game reads the save in another way";
        if (draft) w.ach.id = "draft:" + w.ach.id;
        w.ach.id = prefix + w.ach.id;
        out.all.push_back(std::move(w));
    }
    def.achs.clear();
    if (out.def.reader.empty()) { // (ours can be the one that reads the save)
        out.def = std::move(def);
        out.reads = reads;
        out.gamedata = std::move(gamedata);
        out.blackboard = std::move(blackboard);
    }
    return true;
}

// ---- HomeNX's packs (third_party/homenx/achievement-packs.md) ----

// The same achievement in a pack and in TrophyNX's list, which decides it from the save: that one is kept. Found by
// reading both; what only looks alike ("have 10,000 coins" and "collect 10,000 in total") is not in here.
constexpr struct {
    std::uint64_t title;
    const char *pack, *list;
} kSame[] = {
    {0x0100000000010000, "coins.10k", "coins_10000"},     // A 3D platform game: collect 10,000 coins in all
    {0x0100000000010000, "jumps.10k", "jump_10000"},      // jump 10,000 times
    {0x01006A800016E000, "gold.10000", "gold_10000"},     // A fighting game: have 10,000 gold
    {0x01007EF00011E000, "rupees.1000", "rupees_1000"},   // An older open-world game: have 1,000 Rupees
    {0x01007EF00011E000, "rupees.10000", "rupees_10000"}, // have 10,000 Rupees
    {0x0100A2F006FBE000, "level.99", "level_99"},         // Cat Quest: reach level 99
    {0x0100F2C0115B6000, "rupees.10000", "rupees_10000"}, // An open-world game: have 10,000 Rupees
};

// "main+10+8-4" is "main+C": the packs may add offsets up, TrophyNX's parser wants one.
bool SumOffsets(const std::string& text, std::string& out) {
    out.clear();
    for (std::size_t at = 0; at < text.size();) {
        if (text[at] != '+' && text[at] != '-') {
            out += text[at++];
            continue;
        }
        std::int64_t sum = 0;
        while (at < text.size() && (text[at] == '+' || text[at] == '-')) {
            const bool minus = text[at] == '-';
            char* end = nullptr;
            const char* const from = text.c_str() + at + 1;
            if (!std::isxdigit(static_cast<unsigned char>(*from))) return false;
            const std::uint64_t value = std::strtoull(from, &end, 16);
            sum = static_cast<std::int64_t>(static_cast<std::uint64_t>(sum) + (minus ? 0 - value : value));
            at = static_cast<std::size_t>(end - text.c_str());
        }
        char number[24];
        std::snprintf(number, sizeof(number), "%c%" PRIX64, sum < 0 ? '-' : '+',
                      sum < 0 ? 0 - static_cast<std::uint64_t>(sum) : static_cast<std::uint64_t>(sum));
        out += number;
    }
    return true;
}

// "u32 [main+10]+4 >= 100 <= 9999": one value, one comparison or two that must both hold.
bool ParseCondition(const std::string& text, const std::string& build, mem::MemRule& out) {
    std::vector<std::string> parts;
    for (std::size_t at = 0; (at = text.find_first_not_of(" \t", at)) != std::string::npos;) {
        const std::size_t end = std::min(text.find_first_of(" \t", at), text.size());
        parts.push_back(text.substr(at, end - at));
        at = end;
    }
    mem::Condition c;
    mem::BuildAddrs where{build, {}};
    mem::Address address;
    std::string summed, joined, error;
    std::size_t at = 1;
    mem::Cmp cmp;
    for (; at < parts.size() && !mem::parseCmp(parts[at], cmp); ++at) joined += parts[at];
    if (parts.empty() || !mem::parseValType(parts[0], c.type) || !SumOffsets(joined, summed) || !mem::parseAddress(summed, address, error))
        return false;
    const std::size_t rest = parts.size() - at;
    if (rest != 2 && rest != 4) return false;
    where.addrs.push_back(address);
    c.builds.push_back(where);
    for (; at < parts.size(); at += 2) {
        char* end = nullptr;
        c.target = std::strtod(parts[at + 1].c_str(), &end); // (hex too)
        if (!mem::parseCmp(parts[at], c.cmp) || end == parts[at + 1].c_str() || *end != 0 || !std::isfinite(c.target)) return false;
        out.all.push_back(c);
    }
    return true;
}

bool AddPack(const std::string& path, std::uint64_t title, const std::string& build, Lists& out) {
    std::string text;
    if (path.empty() || !ReadText(path, text, 1u << 20)) return false;
    const std::string sha = sha256Hex(text.data(), text.size());
    const auto trim = [](std::string_view part) {
        const std::size_t from = part.find_first_not_of(" \t\r"), to = part.find_last_not_of(" \t\r");
        return from == std::string_view::npos ? std::string{} : std::string(part.substr(from, to - from + 1));
    };
    std::map<std::string, std::size_t> places; // in `mine`
    std::map<std::string, std::string> rules;  // all of an achievement's conditions, for its hash
    std::vector<Watched> mine;
    std::string section, name;
    std::size_t bad = 0, matched = 0; // matched: the length of the build that was taken
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = trim(std::string_view(text).substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == '#') continue;
        const std::size_t gap = std::min(line.find_first_of(" \t"), line.size());
        const std::string word = line.substr(0, gap), rest = trim(std::string_view(line).substr(gap));
        if (word == "game") {
            name = trim(std::string_view(rest).substr(std::min(rest.find_first_of(" \t"), rest.size())));
        } else if (word == "a") {
            const std::size_t one = rest.find('|'), two = one == std::string::npos ? one : rest.find('|', one + 1);
            Watched w;
            const std::string id = trim(std::string_view(rest).substr(0, one));
            if (id.empty() || two == std::string::npos || places.contains(id)) { ++bad; continue; }
            w.ach.id = "homenx:" + id;
            w.ach.name = trim(std::string_view(rest).substr(one + 1, two - one - 1));
            w.ach.desc = trim(std::string_view(rest).substr(two + 1));
            w.ach.points = 10; // (a pack has no points)
            w.source = Source::memory;
            w.origin = "homenx";
            w.unverified = true;
            w.list_hash = sha.substr(0, 16);
            places[id] = mine.size();
            mine.push_back(std::move(w));
        } else if (word == "build") {
            section = rest;
            for (char& c : section) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        } else if (word == "c") {
            const std::size_t bar = rest.find('|');
            const std::string id = trim(std::string_view(rest).substr(0, bar));
            const auto place = places.find(id);
            if (bar == std::string::npos || place == places.end() || section.empty()) { ++bad; continue; }
            rules[id] += section + " " + trim(std::string_view(rest).substr(bar + 1)) + "\n";
            if (build.empty() || section.size() < matched || build.compare(0, section.size(), section) != 0) continue;
            if (section.size() > matched) { // a longer beginning of the build ID fits better
                matched = section.size();
                for (Watched& w : mine) w.memory.clear();
            }
            Watched& w = mine[place->second];
            mem::MemRule rule;
            if (!ParseCondition(rest.substr(bar + 1), section, rule)) { ++bad; continue; }
            w.ach.rule.target = rule.all[0].target;
            w.ach.rule.showProgress = rule.all[0].cmp == mem::Cmp::Ge && rule.all[0].target > 1;
            w.memory.push_back(std::move(rule));
        } else {
            ++bad;
        }
    }
    if (bad) std::fprintf(stderr, "EDEN_ACHIEVEMENTS pack=%s lines not understood: %zu\n", path.c_str(), bad);
    if (mine.empty()) return false;
    out.memory_sha256 = sha;
    if (out.name.empty()) out.name = name;
    for (Watched& w : mine) {
        const std::string id = w.ach.id.substr(7);
        const bool same = std::any_of(std::begin(kSame), std::end(kSame), [&](const auto& s) {
            return s.title == BaseTitle(title) && id == s.pack &&
                   std::any_of(out.all.begin(), out.all.end(), [&](const Watched& x) { return x.ach.id == s.list && x.why_not.empty(); });
        });
        if (same) continue;
        w.rule_hash = Fnv(rules[id]);
        if (w.memory.empty() && !build.empty()) w.why_not = kOtherBuild;
        out.all.push_back(std::move(w));
    }
    return true;
}

// "Find all 50 purple coins": there are no more than these. 0: it does not say.
double AllOf(const std::string& text) {
    for (std::size_t at = 0; (at = text.find("all ", at)) != std::string::npos; at += 4) {
        if (at != 0 && text[at - 1] != ' ') continue;
        double number = 0;
        for (std::size_t i = at + 4; i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) || text[i] == ','); ++i)
            if (text[i] != ',') number = number * 10 + (text[i] - '0');
        if (number > 0) return number;
    }
    return 0;
}

// The memory rules as counters: "at least this many", with an upper limit or without. (All there are now; another kind
// could not be told from chance.)
void MakeCounters(Lists& out) {
    for (Watched& w : out.all) {
        for (const mem::MemRule& rule : w.memory) {
            const mem::Condition& first = rule.all.front();
            Counter c;
            c.type = first.type;
            c.target = first.target;
            if (first.max > 0) c.upper = first.max;
            bool fits = first.cmp == mem::Cmp::Ge && first.change == mem::Change::None && c.target > 0 && rule.all.size() <= 2 && first.builds.size() >= 1;
            if (rule.all.size() == 2) {
                fits &= rule.all[1].cmp == mem::Cmp::Le;
                c.upper = std::min(c.upper, rule.all[1].target);
            }
            if (!fits || c.upper < c.target) continue;
            c.limit = c.upper;
            c.complete = AllOf(w.ach.desc) == c.target;
            for (const mem::BuildAddrs& build : first.builds)
                for (const mem::Address& address : build.addrs) {
                    c.address = address;
                    w.counters.push_back(c);
                }
        }
        if (!w.memory.empty() && w.counters.empty() && w.why_not.empty()) w.why_not = "this kind of rule is not used here";
    }
    // One value has one limit: the highest a rule on it allows, and never more than all there are.
    std::vector<Counter*> all;
    for (Watched& w : out.all)
        for (Counter& c : w.counters) all.push_back(&c);
    const auto same = [](const Counter& a, const Counter& b) { return a.address.region == b.address.region && a.address.offsets == b.address.offsets; };
    for (Counter* c : all)
        for (const Counter* other : all)
            if (same(*c, *other)) c->limit = std::max(c->limit, other->upper);
    for (Counter* c : all)
        for (const Counter* other : all)
            if (other->complete && same(*c, *other)) c->limit = std::min(c->limit, other->target);
    for (Counter* c : all) c->complete = false;
    for (Counter* c : all)
        for (const Counter* other : all) c->complete |= other->target == c->limit && same(*c, *other);
}

void ReadConfirmed(const Places& places, std::uint64_t title, Lists& out) {
    if (std::none_of(out.all.begin(), out.all.end(), [](const Watched& w) { return w.unverified; })) return;
    std::unique_ptr<Json> best;
    for (const std::string& path : {places.confirmed, places.state + "/confirmed.json"}) {
        std::string text;
        if (path.empty() || !ReadText(path, text, 4u << 20)) continue;
        auto root = std::make_unique<Json>(cJSON_Parse(text.c_str()));
        if (*root && cJSON_IsObject(Get(root->root, "confirmed")) && (!best || Number(root->root, "version") > Number(best->root, "version")))
            best = std::move(root);
    }
    if (!best) return;
    const cJSON* const game = Get(Get(best->root, "confirmed"), Hex(BaseTitle(title)).c_str());
    for (Watched& w : out.all) {
        const cJSON* const entry = w.unverified ? Get(game, w.ach.id.c_str()) : nullptr;
        if (!entry) continue;
        w.confirmed_rule = Text(entry, "rule");
        const cJSON* node = nullptr;
        cJSON_ArrayForEach(node, Get(entry, "builds")) if (cJSON_IsString(node)) w.confirmed_builds.push_back(node->valuestring);
    }
}

#include "pack_lists.h"

// What a save says before its game has really begun: such an achievement only counts in a save that also has the other one.
// (TrophyNX's file stays as it is.)
constexpr struct {
    std::uint64_t title;
    const char *id, *until;
} kUntil[] = {
    // An open-world game begins with full hearts and stamina and takes them away before the first shrine.
    {0x0100F2C0115B6000, "hearts_20", "shrine_1"},
    {0x0100F2C0115B6000, "stamina_3", "shrine_1"},
};

// build: of the running game (or of its last session), for the memory rules.
bool LoadLists(const Places& places, std::uint64_t title, const std::string& build, Lists& out) {
    std::lock_guard library(library_mutex);
    const std::string theirs = FindList(places.lists, title);
    bool any = AddList(theirs, Kind::trophynx, build, out);
    any |= AddList(FindList(places.own_lists, title), Kind::own, build, out);
    // One of the two only: both were made from the same cheats. HomeNX's have more builds, and upper limits.
    if (const std::string pack = FindList(places.packs, title, ".txt"); !pack.empty()) any |= AddPack(pack, title, build, out);
    else if (theirs.empty()) any |= AddList(FindList(places.drafts, title), Kind::draft, build, out);
    any |= AddPacks(places, title, build, out);
    MakeCounters(out);
    ReadConfirmed(places, title, out);
    return any;
}

std::string Tier(const Achievement& a) {
    if (!a.tier.empty()) return a.tier;
    return a.points <= 10 ? "bronze" : a.points <= 25 ? "silver" : a.points <= 50 ? "gold" : "platinum";
}

// ---- the state ----

// ---- the save ----

// The save's files the list reads; without a reader all there are (they say which save it is, save_lines.h).
std::vector<std::string> SaveNames(const Lists& lists, SaveFiles& source) {
    if (!lists.def.reader.empty()) return expandSaveFiles(lists.def.saveFiles, source);
    std::vector<std::pair<std::string, std::uint64_t>> files;
    source.listSaveFiles(files);
    std::vector<std::string> names;
    for (const auto& file : files)
        if (names.size() < 64) names.push_back(file.first);
    return names;
}

// Names, sizes and times of these files: written or changed, the last time says when, also where a copy kept the first.
// `files`: how many are there.
std::string SaveMark(const Lists& lists, const SaveFiles& source, const std::vector<std::string>& names, int& files) {
    std::string text = lists.sha256 + lists.own_sha256 + lists.packs_sha256 + kListsCommit;
    files = 0;
    for (const std::string& name : names) {
        struct stat info{};
        if (!source.Find(name, info)) continue;
        ++files;
        char line[128];
        std::snprintf(line, sizeof(line), "|%lld %lld.%09ld %lld.%09ld", static_cast<long long>(info.st_size),
                      static_cast<long long>(info.st_mtim.tv_sec), static_cast<long>(info.st_mtim.tv_nsec),
                      static_cast<long long>(info.st_ctim.tv_sec), static_cast<long>(info.st_ctim.tv_nsec));
        text += name + line;
    }
    return files ? Fnv(text) : std::string{};
}

bool Met(double value, double target) { return std::isfinite(value) && value + 1e-9 >= target; }

std::int32_t Today() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (!::localtime_r(&now, &local)) return static_cast<std::int32_t>(now / 86400);
    return dayNumber(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
}

// ---- events ----

std::mutex events_mutex;
std::deque<Event> events;
std::atomic<std::size_t> events_waiting{0};

void Push(Event event) {
    std::lock_guard lock(events_mutex);
    if (events.size() >= 256) events.pop_front(); // nobody takes them
    events.push_back(std::move(event));
    events_waiting.store(events.size(), std::memory_order_release);
}

bool LooksWrong(const Watched& w, const Known& known, const std::string& build) {
    return !known.wrong_build.empty() && known.wrong_build == build.substr(0, 16) && known.wrong_rule == w.rule_hash;
}

// how: it was earned in the save that is there (Line::How).
Item ItemOf(const Watched& w, const Known* known, const Again& how, const std::string& build) {
    Item item;
    item.id = w.ach.id, item.name = w.ach.name, item.description = w.ach.desc;
    item.origin = w.origin, item.rule = w.rule_hash;
    const bool earned = known && how.time != 0;
    item.confirmed = w.Confirmed(earned ? known->rule : w.rule_hash, earned ? known->build : build);
    item.tier = Tier(w.ach);
    item.points = w.ach.points, item.hidden = w.ach.hidden;
    item.why_not = w.why_not;
    item.while_playing = w.source == Source::report || w.source == Source::memory;
    const double divisor = w.ach.rule.divisor > 0 ? w.ach.rule.divisor : 1;
    item.target = w.ach.rule.target / divisor;
    item.unit_seconds = w.ach.rule.type == RuleType::PlaytimeHours && w.source == Source::playtime ? 3600 : w.unit_seconds * divisor;
    if (item.why_not.empty() && known && LooksWrong(w, *known, build)) item.why_not = kOtherBuild;
    item.has_progress = w.ach.rule.showProgress && item.why_not.empty();
    if (known) {
        item.value = std::clamp(known->value, 0.0, std::max(w.ach.rule.target, 0.0)) / divisor;
        item.earned = earned;
        if (earned) {
            item.time = how.time;
            item.source = known->source;
            item.existing = known->existing;
            item.after_cheats = how.after_cheats;
            item.why_not.clear();
        }
    }
    return item;
}

// ---- a session ----

struct Note {
    std::string event;
    std::vector<std::uint8_t> data;
};

class Session {
public:
    explicit Session(Start start) : start_(std::move(start)) { start_.title = BaseTitle(start_.title); }

    bool Open() {
        if (start_.title == 0 || start_.user.empty() || !LoadLists(start_.places, start_.title, start_.build_id, lists_)) return false;
        for (const Watched& w : lists_.all)
            if (w.source == Source::report && w.why_not.empty()) reports_wanted_.insert(w.report.event);
        makeDirs(start_.places.state + "/users/" + start_.user);
        makeDirs(start_.places.state + "/keys");
        file_ = StateFile(start_.places, start_.user, start_.title, start_.save_suffix);
        const Loaded loaded = LoadState(file_, state_);
        if (loaded == Loaded::broken) {
            // Kept aside, never written over. What is true now counts as found, not as unlocked.
            state_ = {};
            (void)std::rename(file_.c_str(), (file_ + ".bad").c_str());
            std::fprintf(stderr, "EDEN_ACHIEVEMENTS title=%s the state could not be read: kept as %s.bad\n",
                         Hex(start_.title).c_str(), file_.c_str());
        }
        const std::int64_t now = Now();
        if (loaded != Loaded::ok) {
            state_.created = now;
            // (The play time from before is the game's, whatever version ran. It counts for the usual save.)
            if (start_.save_suffix.empty()) {
                state_.seconds = state_.seeded_seconds = start_.played_seconds;
                state_.sessions = state_.seeded_sessions = start_.played_sessions;
            }
        }
        state_.build = start_.build_id.substr(0, 16);
        folders_ = SaveFolders(start_);
        title_text_ = Hex(start_.title).substr(0, 13); // of any program of the title
        setSaveKeyDir(start_.places.state + "/keys");
        setSaveKeySearchDirs({start_.places.state + "/keys"});
        JsonDoc::setStringDecoder(decodeTreeString); // (its own registration needs its object file linked)
        FindKey();
        began_ = Steady();
        Settle("start");
        // The first session with a cheat: what the save and the play time have now was earned without, and the game does not
        // run yet. It is looked at here, not beside the game, and this once although a cheat is on.
        before_cheats_ = state_.cheats_first == 0 && start_.cheats_on && start_.cheats_on();
        // The play time before this session first: what it already reaches was not reached now.
        LookAtPlay(true);
        if (before_cheats_) {
            for (int tries = 0; tries < 3 && !LookAtSave("start"); ++tries) {}
            before_cheats_ = false;
        }
        (void)CheatsOn();
        ++state_.sessions;
        if (state_.first == 0) state_.first = now;
        state_.last = now;
        state_.PlayedOn(Today());
        std::size_t earned = 0;
        for (const Watched& w : lists_.all)
            if (const auto k = state_.known.find(w.ach.id); k != state_.known.end() && state_.Earned(k->second)) ++earned;
        if (start_.memory.read)
            for (const Watched& w : lists_.all)
                if (const Known& k = state_.known[w.ach.id]; !w.counters.empty() && w.why_not.empty() && !state_.Earned(k) && !LooksWrong(w, k, state_.build)) {
                    Watching& watching = watching_.emplace_back();
                    watching.what = &w;
                    for (const Counter& c : w.counters) watching.tracks.emplace_back().counter = &c;
                }
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS title=%s achievements=%zu earned=%zu reader=%s reports=%zu memory=%zu session=%u build=%s\n",
                     Hex(start_.title).c_str(), lists_.all.size(), earned,
                     lists_.def.reader.empty() ? "-" : lists_.def.reader.c_str(), reports_wanted_.size(), watching_.size(), state_.sessions,
                     start_.build_id.substr(0, 16).c_str());
        pthread_attr_t attributes;
        const bool sized = pthread_attr_init(&attributes) == 0 && pthread_attr_setstacksize(&attributes, 2u << 20) == 0;
        const auto body = [](void* self) -> void* {
            static_cast<Session*>(self)->Run();
            return nullptr;
        };
        running_ = pthread_create(&thread_, sized ? &attributes : nullptr, body, this) == 0;
        if (sized) pthread_attr_destroy(&attributes);
        if (!running_) std::fprintf(stderr, "EDEN_ACHIEVEMENTS no thread\n");
        return running_;
    }

    // No game runs: the save is read when it is not as it was left. True: the state is another now.
    bool LookAway(const std::atomic<bool>* stop) {
        file_ = StateFile(start_.places, start_.user, start_.title, start_.save_suffix);
        const Loaded loaded = LoadState(file_, state_);
        // (A broken one is put right when the game starts. The usual save's first state is made then too: with its play time.)
        if (loaded == Loaded::broken || (loaded == Loaded::none && start_.save_suffix.empty())) return false;
        start_.build_id = state_.build;
        if (!LoadLists(start_.places, start_.title, state_.build, lists_) || lists_.NoKey(start_.places)) return false;
        folders_ = SaveFolders(start_);
        if (struct stat info{}; ::stat(start_.save_root.c_str(), &info) != 0) return false; // (no saves at all: the drive is not there)
        if (loaded == Loaded::none) {
            SaveFiles source(folders_, false);
            if (source.Nothing()) return false;
            state_.created = Now();
        }
        setSaveKeyDir(start_.places.state + "/keys");
        setSaveKeySearchDirs({start_.places.state + "/keys"});
        JsonDoc::setStringDecoder(decodeTreeString);
        began_ = Steady();
        away_ = true, stop_reading_ = stop;
        Settle("away");
        if (dirty_) Save();
        return state_written_;
    }

    void StopMemory() {
        std::lock_guard lock(memory_mutex_); // (a look at it is a few microseconds to a few ms)
        if (looks_)
            std::fprintf(stderr, "EDEN_ACHIEVEMENTS memory looks=%llu us=%.1f most_us=%.0f reads=%llu asleep=%llu woken=%llu rules_left=%zu\n",
                         looks_, look_time_ * 1e6 / static_cast<double>(looks_), longest_look_ * 1e6, reads_, asleep_, woken_, watching_.size());
        looks_ = 0;
        start_.memory.read = nullptr;
    }

    void Close() {
        if (!running_) return;
        StopMemory();
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        pthread_join(thread_, nullptr);
        running_ = false;
    }

    // The game's threads: a note, nothing else.
    void Committed(std::string_view folder) {
        if (lists_.def.reader.empty() || folder.find(title_text_) == std::string_view::npos) return;
        const double now = Steady();
        {
            std::lock_guard lock(mutex_);
            if (commits_.fetch_add(1, std::memory_order_acq_rel) == looked_commits_) first_commit_ = now;
            last_commit_ = now;
        }
        wake_.notify_one();
    }
    void Reported(std::string_view event, std::span<const std::uint8_t> data) {
        if (data.size() > kMaxReport || !reports_wanted_.contains(event)) return;
        {
            std::lock_guard lock(mutex_);
            if (notes_.size() >= kMaxReports) return;
            notes_.push_back({std::string(event), {data.begin(), data.end()}});
        }
        wake_.notify_one();
    }
    std::uint64_t Title() const { return start_.title; }

private:
    void Run() {
        if (start_.on_thread) start_.on_thread();
        LookAtPlay(false);
        LookAtSave("start"); // the save as it was before the game ran
        if (state_.untold) PushFound(std::exchange(state_.untold, 0)); // (with what was found while no game ran)
        Save();
        const Pace pace = Times();
        double last_look = Steady(), next_minute = last_look + pace.minute, last_saved = last_look, next_memory = last_look;
        int again = 0; // looks thrown away in a row
        std::unique_lock lock(mutex_);
        for (;;) {
            const auto due = [&] {
                if (commits_.load() == looked_commits_ && again == 0) return 1e300;
                return std::max(std::min(last_commit_ + pace.settle, first_commit_ + pace.at_most), last_look + pace.between);
            };
            while (!stop_ && notes_.empty()) {
                const double now = Steady(), until = std::min({due(), next_minute, next_memory});
                if (now >= until) break;
                wake_.wait_for(lock, std::chrono::duration<double>(until - now));
            }
            const bool stop = stop_;
            std::vector<Note> notes;
            notes.swap(notes_);
            const double now = Steady();
            const bool look = stop || now >= due();
            lock.unlock();
            if (!notes.empty()) LookAtReports(notes);
            if (!stop && now >= next_memory) next_memory = LookAtMemory() ? now + pace.memory : 1e300;
            if (stop || now >= next_minute) {
                LookAtPlay(false);
                next_minute = now + pace.minute;
            }
            if (look) {
                bool settled = LookAtSave(stop ? "exit" : "commit");
                // The game has stopped, so a file that moved under us does not move for long.
                for (int more = 0; stop && !settled && more < 4; ++more) {
                    ::usleep(50'000);
                    settled = LookAtSave("exit");
                }
                again = settled || again >= 5 ? 0 : again + 1;
                last_look = Steady();
            }
            if (dirty_ || stop || Steady() - last_saved >= pace.keep) {
                Save();
                last_saved = Steady();
            }
            if (stop) return;
            lock.lock();
        }
    }

    // Whether a cheat runs in this session. The title keeps that it did.
    bool CheatsOn() {
        if (before_cheats_ || cheats_ || !start_.cheats_on || !start_.cheats_on()) return cheats_;
        cheats_ = dirty_ = true;
        state_.cheats_last = Now();
        if (state_.cheats_first == 0) state_.cheats_first = state_.cheats_last;
        ++state_.cheats_sessions;
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS title=%s cheats are on: nothing is unlocked in this session\n", Hex(start_.title).c_str());
        return true;
    }

    // An encrypted save whose password file is missing: the game's own files are searched for it, once a session and
    // before the game runs (the core's readers of the game's file are then ours alone).
    void FindKey() {
        const GameDef& def = lists_.def;
        if (def.keyFile.empty() || !start_.game_file) return;
        if (!state_.key_tried.empty() && state_.key_tried == start_.build_id) return;
        struct stat info{};
        if (::stat((start_.places.state + "/keys/" + def.keyFile).c_str(), &info) == 0) return;
        SaveFiles source(folders_, true);
        int files = 0;
        (void)SaveMark(lists_, source, SaveNames(lists_, source), files);
        if (files == 0) return;
        const double began = Steady();
        setSaveKeyGameReader([this](std::uint64_t, const std::string& path, TrophyNx::GameFile& out, std::string& why) {
            GameFile file;
            if (!start_.game_file(path, file) || !file.read) {
                why = "not in the game";
                return false;
            }
            out.size = file.size;
            out.read = [read = std::move(file.read)](std::uint64_t at, void* to, std::size_t bytes) { return read(at, to, bytes); };
            out.close = [] {};
            return true;
        });
        Game game; // no achievements: only the key and whether it opens the save
        applyGameDef(game, def);
        game.id = start_.title;
        try {
            std::lock_guard library(library_mutex);
            evaluateSave(game, source);
        } catch (const std::exception& error) {
            game.debug.push_back(error.what());
        }
        setSaveKeyGameReader({});
        if (game.saveStatus != SaveStatus::Ok) state_.key_tried = start_.build_id;
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS key search ms=%.0f opened=%d\n", (Steady() - began) * 1000,
                     game.saveStatus == SaveStatus::Ok);
        for (const std::string& line : game.debug)
            if (line.find("Password search") != std::string::npos) std::fprintf(stderr, "EDEN_ACHIEVEMENTS %s\n", line.c_str());
    }

    // False: the save changed meanwhile; what was read is thrown away. The first look and those of the menu are `quiet`: the
    // save changed while the app did not see it. What it holds counts as found, and it may be another save (save_lines.h).
    bool LookAtSave(const char* when) {
        const std::uint64_t commits = commits_.load(std::memory_order_acquire);
        const bool quiet = away_ || before_cheats_ || !looked_, during = std::string_view(when) == "commit";
        const auto done = [&] {
            looked_ = true;
            std::lock_guard lock(mutex_);
            looked_commits_ = commits;
            if (commits_.load() != commits) first_commit_ = last_commit_;
            return true;
        };
        // With cheats it is only asked which save it is: the next session without them finds it changed, and reads it.
        const bool cheating = !before_cheats_ && (cheats_ || (start_.cheats_on && start_.cheats_on()));
        if (cheating && !settling_) return CheatsOn(), done();
        std::vector<Achievement> rules;
        for (const Watched& w : lists_.all)
            if (w.source == Source::save && w.why_not.empty()) rules.push_back(w.ach);
        const double began = Steady(), cpu = ThreadCpu();
        SaveFiles source(folders_, false, stop_reading_);
        const std::vector<std::string> names = SaveNames(lists_, source);
        int files = 0;
        const std::string mark = SaveMark(lists_, source, names, files);
        if (files == 0) {
            // (Beside a running game it may be gone for a moment. What it left is seen when the menu opens.)
            if (settling_ && state_.HasSave() && source.Nothing()) GoToNoSave(state_, Now()), dirty_ = true;
            // No save yet: that is a first look too, and what comes later is new.
            for (const Achievement& a : rules) {
                Known& k = state_.known[a.id];
                if (k.looked) continue;
                k.looked = Now();
                k.target = a.rule.target;
                dirty_ = true;
            }
            return done();
        }
        if (mark == state_.save_mark || mark == unreadable_mark_) {
            // What came since, with the save as it was, belongs to it too.
            if (!quiet && !during && mark == state_.save_mark && !state_.save_ids.empty())
                KeepSaveId(state_, std::string(state_.save_ids.back().id), false), dirty_ = true;
            return done();
        }
        Game game;
        applyGameDef(game, lists_.def);
        game.id = start_.title;
        game.achs = std::move(rules);
        game.saveStatus = SaveStatus::Ok;
        try {
            std::lock_guard library(library_mutex);
            if (!game.achs.empty()) Evaluate(game, source);
        } catch (const std::exception& error) { // (out of memory: a length field that is not one)
            game.saveStatus = SaveStatus::Unreadable;
            game.debug.push_back(std::string("  !! ") + error.what());
        }
        const bool ok = game.saveStatus == SaveStatus::Ok;
        const std::string id = ok ? SaveId(source, names) : std::string{};
        source.close();
        if (source.Stopped()) return false;
        if (SaveMark(lists_, source, names, files) != mark || commits_.load(std::memory_order_acquire) != commits) return false;
        // Some of its files could not be read: what is missing is not gone.
        const bool whole = std::none_of(game.debug.begin(), game.debug.end(), [](const std::string& line) {
            return line.find("NOT RECOGNISED") != std::string::npos || line.find("SKIPPED") != std::string::npos;
        });
        int found = 0, unlocked = 0;
        if (ok) {
            if (settling_ && quiet && whole) GoTo(WhichLine(state_, game.achs, id), id);
            if (cheating) return done(); // (that a cheat is on is noted once this is settled)
            for (const Achievement& a : game.achs) {
                Known& k = state_.known[a.id];
                const double value = std::isfinite(a.value) ? a.value : 0;
                const bool first = k.looked == 0, held = Met(value, a.rule.target);
                if (k.earned && !held && !whole) continue;
                if (first) k.looked = Now();
                if (k.earned == 0) k.before = first ? 0 : k.value;
                k.value = value;
                k.target = a.rule.target;
                if (state_.Earned(k)) continue; // (it stays earned in this save)
                if (!held) {
                    if (!k.earned) SeenOpen(k, a.id);
                } else if (k.earned) {
                    EarnedAgain(k, state_.cheats_first != 0);
                } else {
                    Unlock(a.id, Source::save, first || quiet, when);
                    ++(first || quiet ? found : unlocked);
                }
            }
            state_.save_mark = mark;
            KeepSaveId(state_, id, during);
            dirty_ = true;
        } else {
            unreadable_mark_ = mark; // the same bytes are not read again in this session
        }
        if (!lists_.packs.empty() && ThreadCpu() - cpu > Times().pack_work) RestPacks(start_.places, lists_);
        int lines = 0;
        for (const std::string& line : game.debug)
            if (lines < 8 && (line.find("NOT RECOGNISED") != std::string::npos || line.find("SKIPPED") != std::string::npos ||
                              line.find("missing or empty") != std::string::npos || line.find("out of range") != std::string::npos)) {
                std::fprintf(stderr, "EDEN_ACHIEVEMENTS %s\n", line.c_str());
                ++lines;
            }
        if (away_ || settling_) state_.untold += found;
        else if (found) PushFound(found);
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS save when=%s read=%s files=%d bytes=%llu ms=%.1f cpu_ms=%.1f rules=%zu unlocked=%d found=%d\n",
                     when, ok ? "ok" : game.saveStatus == SaveStatus::NeedsKey ? "needs-key" : "no", files,
                     static_cast<unsigned long long>(source.BytesRead()), (Steady() - began) * 1000, (ThreadCpu() - cpu) * 1000,
                     game.achs.size(), unlocked, found);
        return done();
    }

    // Before the game runs: the save that is there, when it is not as it was left. Another one brings its own of everything.
    void Settle(const char* when) {
        SaveFiles source(folders_, false, stop_reading_);
        int files = 0;
        const std::string mark = SaveMark(lists_, source, SaveNames(lists_, source), files);
        if (files == 0 ? !state_.HasSave() : mark == state_.save_mark) return;
        if (state_.HasSave() || !state_.others.empty() || away_) {
            settling_ = true;
            for (int tries = 0; tries < 3 && !LookAtSave(when) && !source.Stopped(); ++tries) {}
            settling_ = false;
        }
    }

    void GoTo(int line, const std::string& id) {
        GoToLine(state_, line, Now());
        const bool back = GoToContent(state_, id);
        if (line < 0 && !back) return;
        dirty_ = true;
        std::fprintf(stderr, "EDEN_ACHIEVEMENTS title=%s %s save is there: %zu others, branch %d of %zu\n", Hex(start_.title).c_str(),
                     line < 0 ? "an earlier" : "another", state_.others.size(), state_.now.branch, state_.branches.size());
    }

    // It was earned in another branch of this save, and now in this one: shown again, and nothing is told or sent.
    void EarnedAgain(Known& k, bool after_cheats) {
        k.again.push_back({state_.now, Now(), after_cheats});
        dirty_ = true;
    }

    // The list's save files at once; or, with an achievement of kUntil still open or one that takes several things ("all"),
    // one by one, as these have to be in the same save.
    void Evaluate(Game& game, SaveFiles& files) {
        GameData::View view(files, [this](const std::vector<std::uint8_t>& save, std::string& json) {
            return lists_.blackboard.empty() ? GameData::ToJson(save, lists_.gamedata, json)
                                             : Blackboard::ToJson(save, lists_.blackboard, json);
        });
        SaveSource& source = lists_.gamedata.empty() && lists_.blackboard.empty() ? static_cast<SaveSource&>(files) : view;
        std::vector<std::pair<std::size_t, std::size_t>> waiting; // of game.achs, of `also`
        std::vector<Achievement> also;
        for (const auto& u : kUntil) {
            if (u.title != start_.title) continue;
            const auto at = std::find_if(game.achs.begin(), game.achs.end(), [&](const Achievement& a) { return a.id == u.id; });
            const auto other = std::find_if(lists_.all.begin(), lists_.all.end(), [&](const Watched& w) { return w.ach.id == u.until; });
            if (at == game.achs.end()) continue;
            if (other == lists_.all.end()) { game.achs.erase(at); continue; } // (it stays open)
            waiting.push_back({static_cast<std::size_t>(at - game.achs.begin()), also.size()});
            also.push_back(other->ach);
        }
        const bool several = std::any_of(game.achs.begin(), game.achs.end(), [](const Achievement& a) { return a.rule.type == RuleType::All; });
        if (waiting.empty() && !several) return evaluateSave(game, source);
        Game one = game;
        one.achs.insert(one.achs.end(), also.begin(), also.end());
        for (Achievement& a : game.achs) a.value = 0;
        game.saveStatus = SaveStatus::NoSave;
        for (const std::string& file : expandSaveFiles(game.saveFiles, source)) {
            struct stat info{};
            if (!files.Find(file, info)) continue;
            one.saveFiles = {file};
            one.debug.clear();
            evaluateSave(one, source);
            game.debug.insert(game.debug.end(), one.debug.begin(), one.debug.end());
            if (one.saveStatus != SaveStatus::Ok) {
                if (game.saveStatus != SaveStatus::Ok) game.saveStatus = one.saveStatus;
                continue;
            }
            game.saveStatus = SaveStatus::Ok;
            for (const auto& [at, until] : waiting) {
                const Achievement& other = one.achs[game.achs.size() + until];
                if (!Met(other.value, other.rule.target)) one.achs[at].value = 0;
            }
            for (std::size_t i = 0; i < game.achs.size(); ++i) game.achs[i].value = std::max(game.achs[i].value, one.achs[i].value);
        }
    }

    // before: what was played before this session, for the rules that were never decided.
    void LookAtPlay(bool before) {
        if (!before) {
            // Whole seconds since the last count, into the total.
            const auto played = static_cast<std::uint64_t>(std::clamp(Steady() - began_, 0.0, 48.0 * 3600));
            if (played > counted_) {
                state_.seconds += played - counted_;
                counted_ = played;
            }
            state_.last = Now();
            state_.PlayedOn(Today());
        }
        if (CheatsOn()) return; // (the time counts, and is looked at in the next session without them)
        int found = 0;
        const DayStats days = dayStats(state_.Days());
        for (const Watched& w : lists_.all) {
            if (w.source != Source::playtime || !w.why_not.empty()) continue;
            Known& k = state_.known[w.ach.id];
            if (state_.Earned(k) || (before && k.looked)) continue;
            double value = 0;
            switch (w.ach.rule.type) {
            case RuleType::PlaytimeHours: value = static_cast<double>(state_.seconds) / 3600; break;
            case RuleType::Launches: value = state_.sessions; break;
            case RuleType::DaysPlayed: value = days.days; break;
            case RuleType::StreakDays: value = days.longestStreak; break;
            case RuleType::ComebackDays: value = days.longestGap; break;
            case RuleType::WeekendDays: value = days.weekendDays; break;
            case RuleType::WeekdaysCovered: value = days.weekdaysCovered; break;
            case RuleType::SpanDays: value = days.spanDays; break;
            case RuleType::Screenshots: value = Screenshots(); break;
            default: continue;
            }
            if (k.looked == 0) k.looked = Now();
            k.before = before ? 0 : k.value;
            k.value = value;
            k.target = w.ach.rule.target;
            if (!Met(value, k.target)) continue;
            Unlock(w.ach.id, Source::playtime, before, before ? "start" : "play");
            found += before;
        }
        if (found) PushFound(found);
    }

    // The pictures the game saved to the album. (A picture taken with the PS5's Create button is not among them.)
    int Screenshots() const {
        if (start_.places.screenshots.empty()) return 0;
        const std::string prefix = Lower(Hex(start_.title)) + "_";
        int count = 0;
        for (const std::string& name : listDir(start_.places.screenshots)) count += name.compare(0, prefix.size(), prefix) == 0;
        return count;
    }

    // The game's memory, or what it held when it was last read, while it sleeps: nothing wrote to it since, or it would be
    // awake. Only what was never read is brought back, now and then.
    bool ReadGame(std::uint64_t address, void* to, std::size_t bytes) {
        ++reads_;
        MemoryRead read = start_.memory.read(address, to, bytes, false);
        if (read == MemoryRead::asleep) {
            ++asleep_;
            if (const auto known = last_read_.find(address); known != last_read_.end() && known->second.second >= bytes) {
                std::memcpy(to, known->second.first.data(), bytes);
                return true;
            }
            const double now = Steady();
            if (now < next_wake_) return false;
            next_wake_ = now + Times().wake;
            ++woken_;
            read = start_.memory.read(address, to, bytes, true);
        }
        if (read != MemoryRead::ok) return false;
        if (last_read_.size() > 4096) last_read_.clear(); // (a pointer that moves all the time)
        auto& kept = last_read_[address];
        if (kept.second > bytes) std::memcpy(kept.first.data(), to, bytes);
        else std::memcpy(kept.first.data(), to, kept.second = bytes);
        return true;
    }

    // Whether a track beside this one gives impossible values: an address that is wrong for one is wrong for its neighbors.
    template <typename Function>
    void EachBeside(const Track& track, Function&& function) {
        for (Watching& w : watching_)
            for (Track& other : w.tracks)
                if (other.counter->Beside(*track.counter)) function(other);
    }

    // False: there is nothing to look at any more.
    bool LookAtMemory() {
        std::lock_guard lock(memory_mutex_);
        if (!start_.memory.read || watching_.empty() || CheatsOn()) return false;
        const double began = Steady();
        const mem::Bases bases{start_.memory.main, start_.memory.heap, start_.memory.alias};
        const mem::Reader read = [this](std::uint64_t address, void* to, std::size_t bytes) { return ReadGame(address, to, bytes); };
        const bool in_play = began - began_ >= Times().play;
        for (Watching& w : watching_)
            for (Track& track : w.tracks) {
                std::uint64_t address = 0;
                double value = 0;
                // (a pointer that is not there: the game is loading, and says nothing)
                if (mem::resolve(track.counter->address, bases, read, address) && mem::readValue(track.counter->type, address, read, value))
                    track.Look(value, in_play);
                else track.unread = true;
            }
        bool gone = false;
        for (Watching& w : watching_) {
            Known& k = state_.known[w.what->ach.id];
            for (Track& track : w.tracks) {
                if (track.Wrong()) {
                    EachBeside(track, [&](Track& other) { other.wrong = true; });
                    std::fprintf(stderr, "EDEN_ACHIEVEMENTS address looks wrong here: title=%s id=%s build=%s last=%.10g limit=%.10g impossible=%d jumps=%d of %d\n",
                                 Hex(start_.title).c_str(), w.what->ach.id.c_str(), state_.build.c_str(), track.seen, track.counter->limit,
                                 track.impossible_ever, track.jumps, track.looks_in_play);
                }
                if (!track.Settled()) continue;
                if (track.value < track.counter->target && (k.looked == 0 || k.value != track.value)) {
                    if (k.looked == 0) k.looked = Now(), dirty_ = true;
                    k.target = w.what->ach.rule.target;
                    k.value = track.value;
                }
                const char* const proof = track.Proof();
                if (!proof || track.wrong) continue;
                bool doubtful = false;
                EachBeside(track, [&](const Track& other) { doubtful |= other.since_impossible < Track::kSettle || other.wrong; });
                if (doubtful) continue;
                if (track.crossed) SeenOpen(k, w.what->ach.id); // (not after a jump: a loaded save may have had it already)
                if (k.looked == 0) k.looked = Now();
                k.value = track.value;
                k.before = track.below_value;
                k.target = w.what->ach.rule.target;
                k.proof = proof;
                Unlock(w.what->ach.id, Source::memory, false, "play");
                w.done = gone = true;
                break;
            }
        }
        for (Watching& w : watching_) {
            const std::size_t before = w.tracks.size();
            std::erase_if(w.tracks, [](const Track& track) { return track.wrong; });
            if (w.done || !w.tracks.empty() || before == 0) continue;
            // None of its addresses is any good: aside, for this version of the game and this rule.
            Known& k = state_.known[w.what->ach.id];
            k.wrong_build = state_.build;
            k.wrong_rule = w.what->rule_hash;
            k.value = 0;
            w.done = gone = dirty_ = true;
        }
        if (gone) std::erase_if(watching_, [](const Watching& w) { return w.done; });
        // What there is to see at the rules' addresses: after a minute of play, then every ten.
        if (in_play && looks_in_play_++ % 600 == Track::kSettle) {
            std::string line;
            for (const Watching& w : watching_)
                for (const Track& track : w.tracks) {
                    char text[48];
                    std::snprintf(text, sizeof(text), "=%.10g/%.10g", track.seen, track.counter->target);
                    if (line.size() < 1500) line += " " + w.what->ach.id + (track.unread ? "=-" : text);
                }
            std::fprintf(stderr, "EDEN_ACHIEVEMENTS memory values:%s\n", line.c_str());
        }
        const double took = Steady() - began;
        ++looks_;
        look_time_ += took;
        longest_look_ = std::max(longest_look_, took);
        return !watching_.empty();
    }

    void LookAtReports(const std::vector<Note>& notes) {
        if (CheatsOn()) return;
        for (const Note& note : notes) {
            std::string error;
            std::unique_lock library(library_mutex);
            const Json report{msgpackToJson(note.data.data(), note.data.size(), error)};
            library.unlock();
            if (!report) continue;
            for (const Watched& w : lists_.all) {
                if (w.source != Source::report || !w.why_not.empty() || w.report.event != note.event) continue;
                Known& k = state_.known[w.ach.id];
                if (state_.Earned(k)) continue;
                if (k.looked == 0) k.looked = Now(), dirty_ = true;
                k.target = w.ach.rule.target;
                const double more = Counts(w.report, report.root, k.seen);
                if (!Met(k.value + more, k.target)) SeenOpen(k, w.ach.id);
                if (more <= 0) continue;
                k.before = k.value;
                k.value += more;
                dirty_ = true;
                if (Met(k.value, k.target)) Unlock(w.ach.id, Source::report, false, "report");
            }
        }
    }

    // A rule that is not confirmed was looked at in this build and does not hold yet. Only then can we say that we saw it
    // being earned: a rule that always holds, or did before we came, never gets here.
    void SeenOpen(Known& k, const std::string& id) {
        const auto w = std::find_if(lists_.all.begin(), lists_.all.end(), [&](const Watched& x) { return x.ach.id == id; });
        if (w == lists_.all.end() || !w->unverified) return;
        if (std::string mark = w->rule_hash + " " + state_.build; k.open != mark) k.open = std::move(mark), dirty_ = true;
    }

    // For the server that counts who earned what is not confirmed yet (sharing_queue.h). Not what the save brought from
    // before this session ("start"), nor anything with a cheat ever used in the game or with mods.
    void Share(const Known& k, const Watched& w, const char* when) const {
        if (!start_.share || !k.unverified || k.existing || k.modified || cheats_ || state_.cheats_first != 0) return;
        if (std::string_view(when) == "start" || k.open != w.rule_hash + " " + state_.build) return;
        // (A pack's go to the server the pack is from: market.h.)
        (void)Sharing::Note(start_.places.state + (w.origin == std::string_view("pack") ? "/packs" : ""), {Hex(start_.title), w.ach.id, w.rule_hash, state_.build});
    }

    void Unlock(const std::string& id, Source source, bool existing, const char* when) {
        const auto w = std::find_if(lists_.all.begin(), lists_.all.end(), [&](const Watched& x) { return x.ach.id == id; });
        if (w == lists_.all.end()) return;
        Known& k = state_.known[id];
        const bool after_cheats = state_.cheats_first != 0 && source != Source::playtime && (source != Source::report || w->report.cheats_help);
        if (k.earned) return EarnedAgain(k, after_cheats);
        k.earned = Now();
        k.at = state_.now;
        k.source = source;
        k.origin = w->origin;
        k.existing = existing;
        k.when = when;
        k.rule = w->rule_hash;
        k.list = w->list_hash;
        k.app = start_.app_version;
        k.game = start_.game_version;
        k.build = start_.build_id.substr(0, 16);
        k.modified = start_.modified;
        k.unverified = !w->Confirmed(w->rule_hash, start_.build_id);
        k.after_cheats = after_cheats;
        Share(k, *w, when);
        k.seen.clear(), k.open.clear();
        k.session = std::round((Steady() - began_) * 10) / 10;
        dirty_ = true;
        std::fprintf(stderr, "EDEN_ACHIEVEMENT %s title=%s id=%s origin=%s source=%s when=%s value=%.10g/%.10g points=%d%s%s%s name=\"%s\"\n",
                     existing ? "found" : "unlocked", Hex(start_.title).c_str(), id.c_str(), w->origin, Name(source), when, k.value,
                     k.target, w->ach.points, k.unverified ? " unverified" : "", k.proof.empty() ? "" : (" proof=" + k.proof).c_str(), k.after_cheats ? " after_cheats" : "", w->ach.name.c_str());
        if (existing) return; // one notice for all of them
        Event event;
        event.title = start_.title;
        event.game = lists_.name;
        event.item = ItemOf(*w, &k, state_.How(k), start_.build_id);
        Push(std::move(event));
    }
    void PushFound(int count) {
        Event event;
        event.kind = Event::Kind::found;
        event.title = start_.title;
        event.game = lists_.name;
        event.count = count;
        Push(std::move(event));
    }

    void Save() {
        dirty_ = false;
        if (cheats_) state_.cheats_last = Now();
        state_written_ = WriteText(file_, FormatState(state_, lists_, start_.user, start_.title));
        if (!state_written_)
            std::fprintf(stderr, "EDEN_ACHIEVEMENTS could not write %s: %s\n", file_.c_str(), std::strerror(errno));
    }

    Start start_;
    Lists lists_;
    State state_; // this module's thread only, once it runs
    std::string file_, unreadable_mark_, title_text_;
    std::vector<std::string> folders_;
    std::set<std::string, std::less<>> reports_wanted_;
    double began_ = 0;
    std::uint64_t counted_ = 0;
    bool dirty_ = false, cheats_ = false, before_cheats_ = false;
    bool looked_ = false;    // at the save, once in this session
    bool settling_ = false;  // nothing of this session is in the state yet: another save may take its place
    bool away_ = false;      // no game runs
    bool state_written_ = false;
    const std::atomic<bool>* stop_reading_ = nullptr;

    // Memory rules (memory_mutex_).
    struct Watching {
        const Watched* what = nullptr; // into lists_.all
        std::vector<Track> tracks;
        bool done = false;
    };
    std::mutex memory_mutex_;
    std::vector<Watching> watching_; // not earned yet
    std::unordered_map<std::uint64_t, std::pair<std::array<std::uint8_t, 8>, std::size_t>> last_read_;
    double next_wake_ = 0, look_time_ = 0, longest_look_ = 0;
    unsigned long long looks_in_play_ = 0;
    unsigned long long looks_ = 0, reads_ = 0, asleep_ = 0, woken_ = 0;

    pthread_t thread_{};
    bool running_ = false;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::atomic<std::uint64_t> commits_{0};
    std::uint64_t looked_commits_ = 0;
    double first_commit_ = 0, last_commit_ = 0;
    std::vector<Note> notes_;
};

// The session, and how many of the game's threads are in it: End waits for them. Without a session they stop at
// the first load.
std::atomic<Session*> current{nullptr};
std::atomic<int> inside{0};
Session* session = nullptr; // main's

struct Inside {
    Session* at = nullptr;
    Inside() {
        if (current.load(std::memory_order_relaxed) == nullptr) return;
        inside.fetch_add(1, std::memory_order_seq_cst);
        at = current.load(std::memory_order_seq_cst);
        if (!at) inside.fetch_sub(1, std::memory_order_seq_cst);
    }
    ~Inside() {
        if (at) inside.fetch_sub(1, std::memory_order_seq_cst);
    }
    Inside(const Inside&) = delete;
    Inside& operator=(const Inside&) = delete;
};
} // namespace

Pace& Times() {
    static Pace pace;
    return pace;
}

bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_ACHIEVEMENTS");
        return !(value != nullptr && value[0] == '0');
    }();
    return on;
}

List Load(const Places& places, const std::string& user, std::uint64_t title, const std::string& save_suffix) {
    List out;
    Lists lists;
    if (!Enabled()) return out;
    State state;
    if (LoadState(StateFile(places, user, title, save_suffix), state) != Loaded::ok) state = {};
    if (!LoadLists(places, title, state.build, lists)) return out;
    out.title = BaseTitle(title);
    out.name = lists.name;
    const bool no_key = lists.NoKey(places);
    for (Watched& w : lists.all) {
        if (no_key && w.source == Source::save && w.why_not.empty())
            w.why_not = "the save is encrypted, and its password was not found in the game yet";
        const auto known = state.known.find(w.ach.id);
        out.items.push_back(ItemOf(w, known == state.known.end() ? nullptr : &known->second, known == state.known.end() ? Again{} : state.How(known->second), state.build));
    }
    Aside::Count(out, Aside::Read(places.state, user, title, save_suffix));
    return out;
}

bool LookAway(Start start, const std::atomic<bool>* stop) {
    if (!Enabled() || start.title == 0 || start.user.empty()) return false;
    return Session(std::move(start)).LookAway(stop);
}

bool TakeEvent(Event& out) {
    if (events_waiting.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard lock(events_mutex);
    if (events.empty()) return false;
    out = std::move(events.front());
    events.pop_front();
    events_waiting.store(events.size(), std::memory_order_release);
    return true;
}

void Begin(Start start) {
    End();
    if (!Enabled()) return;
    session = new Session(std::move(start));
    if (!session->Open()) {
        delete session;
        session = nullptr;
        return;
    }
    current.store(session, std::memory_order_seq_cst);
}

void StopMemory() {
    if (session) session->StopMemory();
}

void End() {
    if (!session) return;
    current.store(nullptr, std::memory_order_seq_cst);
    while (inside.load(std::memory_order_seq_cst) != 0) ::usleep(100);
    const double began = Steady();
    session->Close();
    std::fprintf(stderr, "EDEN_ACHIEVEMENTS end ms=%.0f\n", (Steady() - began) * 1000);
    delete session;
    session = nullptr;
}

void SaveCommitted(std::string_view save_dir) noexcept {
    const Inside in;
    if (in.at) in.at->Committed(save_dir);
}

void Report(std::uint64_t title, std::span<const std::uint8_t> name, std::span<const std::uint8_t> data) noexcept {
    const Inside in;
    if (!in.at || BaseTitle(title) != in.at->Title()) return;
    const std::string_view text(reinterpret_cast<const char*>(name.data()), name.size());
    in.at->Reported(text.substr(0, text.find('\0')), data);
}

} // namespace Eden::Achievements
