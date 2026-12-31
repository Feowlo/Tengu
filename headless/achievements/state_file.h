// SPDX-License-Identifier: GPL-3.0-or-later
// The state file, <data>/achievements/users/<user>/<title>.json; of a game version with a save of its own (game_versions.h)
// <title>.version-<key>.json, with only what belongs to that save:
//
//   format        1
//   title, user   16 and 32 hex digits
//   created       Unix time of the first look
//   list          {name, commit (TrophyNX's), sha256 (of the list file), own_sha256 (of our list, play reports)}
//   play          {seconds, sessions, seeded_seconds, seeded_sessions, first, last, days: [days since 1970, local]}
//                 the user's own. seeded: what play-time.txt had before this file existed.
//   cheats        {first, last: Unix times, sessions}: a cheat was on in this game. Not there: never
//   key_tried     the game's build whose own files held no password for its encrypted save
//   build         the game's build ID in the last session
//   save_mark     names, sizes and times of the save's files, and the list, when they were last read. Empty: no save
//   step          counts the contents of the save that were kept: what is earned has the step it was earned in
//   save_ids      [[hash, branch, step, seconds, sessions]]: what the save held at the ends of sessions and at the first
//                 looks, the latest last, and the play time then. By the hash a save that was swapped away, or an older
//                 backup of it, is known again (save_lines.h)
//   save_id_open  the last of them was read while the game ran: the next one takes its place
//   branch        when an older backup is played on, a branch begins, and what was earned after that backup is not in it.
//   branches      [[parent, step]] of branch 1, 2...: where they began. 0 is the first one. Not there: 0, none
//   days_in       [[day, branch, step]], when there are branches: play.days are those of the branch
//   untold        so many were found while no game ran: the next start of the game says so, once
//   other_saves   [{created, play, cheats, save_mark, save_ids..., untold, achievements}]: other saves that were in this
//                 place. Each has all of its own, and is the current one again when its save returns
//   achievements  {<id>: {
//       looked      Unix time its rule was first decided
//       value       the last value read, target its goal
//       earned      Unix time. The rest is there only with it:
//       branch, step  where it was earned (not there: 0). It is shown where that is part of what the save went through
//       again       [[branch, step, time, after_cheats 0 or 1]]: earned once more in a branch that did not have it
//       source      "save", "report", "playtime" or "memory"
//       origin      whose list: "trophynx", "eglantineps5", "homenx", "trophynx-draft" or "pack"
//       unverified  its rule was not a confirmed one then (homenx, trophynx-draft)
//       after_cheats  cheats were used in an earlier session (not kept where a save made with them is no help: play time,
//                   and reports whose rule says so)
//       seen        while a report rule counts different values: those it had
//       open        not a confirmed rule: the hash of the rule and the build in which it was looked at and did not hold
//       proof       memory: what showed that the value is a real one: "counts", "crossed" or "complete" (Track::Proof)
//       session     seconds since the launch
//       existing    it was true at the first look
//       when        "start" (before the game ran: the save changed while we were not there), "away" (the same, seen by
//                   the menu), "commit", "exit", "play" (while playing, memory too), "report"
//       before      the value at the look before, so a step that was watched can be told from a jump (memory: the last
//                   one with which the rule did not hold)
//       rule, list  a hash of the rule and the start of the list's sha256, as they were then
//       app, game, build   the versions of EglantinePS5 and of the game, and the game's build ID
//       modified    mods were on }}
//
// wrong_build, wrong_rule: "address looks wrong here". The memory rule with this hash gave impossible values in this build of
// the game, and is not looked at there again.
//
// The IDs of memory rules begin with "homenx:" and "draft:", those of a player's pack with "pack:<its code>:". An entry stays when its achievement leaves the list, and
// no record of an earned one is ever deleted, but for the memory rules of the first builds that were marked "early": those
// had read a game that was still loading.
#pragma once
#include "engine_files.h"
#include "achievements.h"

#include <array>
#include <initializer_list>
#include <map>
#include <set>

namespace Eden::Achievements {
namespace {
using namespace TrophyNx;

constexpr const char* kListsCommit = "537d6a57"; // third_party/trophynx/SOURCE.json
constexpr const char* kSources[] = {"", "save", "report", "playtime", "memory"};
const char* Name(Source source) { return kSources[static_cast<std::size_t>(source)]; }
Source SourceOf(std::string_view name) {
    for (std::size_t i = 1; i < std::size(kSources); ++i)
        if (name == kSources[i]) return static_cast<Source>(i);
    return Source::none;
}

// The list the state was made with.
struct ListFacts {
    std::string name, sha256, own_sha256, memory_sha256;
};

// A place in the history of a save: which branch, and how many contents of it were kept before.
struct Point {
    int branch = 0, step = 0;
};
struct Again {
    Point at;
    std::int64_t time = 0;
    bool after_cheats = false;
};
struct KeptSave {
    std::string id;
    Point at;
    std::uint64_t seconds = 0;
    std::uint32_t sessions = 0;
};

struct Known {
    std::int64_t looked = 0, earned = 0;
    double value = 0, target = 1, before = 0;
    Source source = Source::none;
    bool existing = false, modified = false, unverified = false, after_cheats = false;
    Point at;
    std::vector<Again> again;
    double session = 0;
    std::set<std::string> seen;
    std::string proof, wrong_build, wrong_rule, open;
    std::string origin, when, rule, list, app, game, build;
};

// All that is known of one save.
struct Line {
    std::int64_t created = 0;
    std::uint64_t seconds = 0, seeded_seconds = 0;
    std::uint32_t sessions = 0, seeded_sessions = 0;
    std::int64_t first = 0, last = 0;
    std::set<std::array<std::int32_t, 3>> days; // day, branch, step
    std::int64_t cheats_first = 0, cheats_last = 0; // when a cheat was on
    std::uint32_t cheats_sessions = 0;
    std::string save_mark;
    std::vector<KeptSave> save_ids;
    std::vector<Point> branches; // where branch 1, 2... began
    Point now{0, 1};
    bool save_id_open = false;
    int untold = 0;
    std::map<std::string, Known> known;
    // Whether what happened there is part of what the save that is there went through.
    bool Has(Point then) const {
        Point at = now;
        for (std::size_t steps = 0; steps <= branches.size(); ++steps) {
            if (then.branch == at.branch) return then.step <= at.step;
            if (at.branch <= 0 || static_cast<std::size_t>(at.branch) > branches.size()) return false;
            at = branches[static_cast<std::size_t>(at.branch - 1)];
        }
        return false;
    }
    // How it was earned in this save; time 0: it was not.
    Again How(const Known& k) const {
        if (k.earned == 0 || Has(k.at)) return {k.at, k.earned, k.after_cheats};
        const auto again = std::find_if(k.again.begin(), k.again.end(), [this](const Again& a) { return Has(a.at); });
        return again != k.again.end() ? *again : Again{};
    }
    bool Earned(const Known& k) const { return How(k).time != 0; }
    std::set<std::int32_t> Days() const {
        std::set<std::int32_t> out;
        for (const auto& [day, branch, step] : days)
            if (Has({branch, step})) out.insert(day);
        return out;
    }
    void PlayedOn(std::int32_t day) {
        if (!Days().contains(day)) days.insert({day, now.branch, now.step});
    }
    bool HasSave() const { return !save_mark.empty() || !save_ids.empty(); }
    bool Blank() const {
        return !HasSave() && std::none_of(known.begin(), known.end(), [](const auto& k) { return k.second.earned != 0; });
    }
};
// The save that is there now, and the others that were in its place.
struct State : Line {
    std::string key_tried, build;
    std::vector<Line> others;
};

std::string StateFile(const Places& places, const std::string& user, std::uint64_t title, const std::string& save_suffix) {
    return places.state + "/users/" + user + "/" + Hex(BaseTitle(title)) + save_suffix + ".json";
}

void LoadLine(const cJSON* from, Line& out) {
    const auto count = [](std::int64_t v) { return static_cast<std::uint64_t>(std::max<std::int64_t>(v, 0)); };
    out.created = Whole(from, "created");
    out.save_mark = Text(from, "save_mark");
    const auto at = [](const cJSON* list, int i) {
        const cJSON* const v = cJSON_GetArrayItem(list, i);
        return cJSON_IsNumber(v) ? std::max<std::int64_t>(static_cast<std::int64_t>(v->valuedouble), 0) : 0;
    };
    const auto point = [&at](const cJSON* list, int i) { return Point{static_cast<int>(at(list, i)), static_cast<int>(at(list, i + 1))}; };
    const cJSON* id = nullptr;
    cJSON_ArrayForEach(id, Get(from, "save_ids"))
        if (const cJSON* const hash = cJSON_GetArrayItem(id, 0); cJSON_IsString(hash))
            out.save_ids.push_back({hash->valuestring, point(id, 1), static_cast<std::uint64_t>(at(id, 3)), static_cast<std::uint32_t>(at(id, 4))});
    // (A branch begins in an earlier one.)
    const cJSON* branch = nullptr;
    cJSON_ArrayForEach(branch, Get(from, "branches"))
        if (const Point began = point(branch, 0); began.branch <= static_cast<int>(out.branches.size())) out.branches.push_back(began);
    out.now = {std::clamp(static_cast<int>(Whole(from, "branch")), 0, static_cast<int>(out.branches.size())), std::max(1, static_cast<int>(Whole(from, "step")))};
    out.save_id_open = cJSON_IsTrue(Get(from, "save_id_open"));
    out.untold = static_cast<int>(std::clamp<std::int64_t>(Whole(from, "untold"), 0, 9999));
    if (const cJSON* cheats = Get(from, "cheats")) {
        out.cheats_first = std::max<std::int64_t>(Whole(cheats, "first"), 1);
        out.cheats_last = Whole(cheats, "last");
        out.cheats_sessions = static_cast<std::uint32_t>(count(Whole(cheats, "sessions")));
    }
    const cJSON* play = Get(from, "play");
    out.seconds = count(Whole(play, "seconds"));
    out.sessions = static_cast<std::uint32_t>(count(Whole(play, "sessions")));
    out.seeded_seconds = count(Whole(play, "seeded_seconds"));
    out.seeded_sessions = static_cast<std::uint32_t>(count(Whole(play, "seeded_sessions")));
    out.first = Whole(play, "first");
    out.last = Whole(play, "last");
    const cJSON* node = nullptr;
    cJSON_ArrayForEach(node, Get(play, "days"))
        if (cJSON_IsNumber(node) && !Get(from, "days_in")) out.days.insert({node->valueint, 0, 0});
    cJSON_ArrayForEach(node, Get(from, "days_in")) {
        const Point where = point(node, 1);
        out.days.insert({static_cast<std::int32_t>(at(node, 0)), where.branch, where.step});
    }
    cJSON_ArrayForEach(node, Get(from, "achievements")) {
        if (!node->string || !cJSON_IsObject(node)) continue;
        Known& k = out.known[node->string];
        k.looked = Whole(node, "looked");
        k.value = Number(node, "value");
        k.target = Number(node, "target", 1);
        k.earned = Whole(node, "earned");
        const cJSON* seen = nullptr;
        k.wrong_build = Text(node, "wrong_build");
        k.wrong_rule = Text(node, "wrong_rule");
        k.open = Text(node, "open");
        cJSON_ArrayForEach(seen, Get(node, "seen")) if (cJSON_IsString(seen)) k.seen.insert(seen->valuestring);
        if (k.earned == 0) continue;
        k.source = SourceOf(Text(node, "source"));
        if (k.source == Source::memory && cJSON_IsTrue(Get(node, "early"))) { // (never a real one)
            k = {};
            continue;
        }
        k.proof = Text(node, "proof");
        k.existing = cJSON_IsTrue(Get(node, "existing"));
        k.modified = cJSON_IsTrue(Get(node, "modified"));
        k.unverified = cJSON_IsTrue(Get(node, "unverified"));
        k.after_cheats = cJSON_IsTrue(Get(node, "after_cheats"));
        k.at = {static_cast<int>(Whole(node, "branch")), static_cast<int>(Whole(node, "step"))};
        const cJSON* again = nullptr;
        cJSON_ArrayForEach(again, Get(node, "again")) k.again.push_back({point(again, 0), at(again, 2), at(again, 3) != 0});
        k.session = Number(node, "session");
        k.before = Number(node, "before");
        for (const auto& [key, to] : {std::pair{"origin", &k.origin}, {"when", &k.when}, {"rule", &k.rule}, {"list", &k.list},
                                      {"app", &k.app}, {"game", &k.game}, {"build", &k.build}})
            *to = Text(node, key);
    }
}

enum class Loaded { none, ok, broken };
Loaded LoadState(const std::string& path, State& out) {
    std::string text;
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) return Loaded::none;
    if (!ReadText(path, text)) return Loaded::broken;
    std::unique_lock library(library_mutex);
    const Json root{cJSON_Parse(text.c_str())};
    library.unlock();
    if (!root || Number(root.root, "format") != 1 || !cJSON_IsObject(Get(root.root, "achievements"))) return Loaded::broken;
    out.key_tried = Text(root.root, "key_tried");
    out.build = Text(root.root, "build");
    LoadLine(root.root, out);
    const cJSON* other = nullptr;
    cJSON_ArrayForEach(other, Get(root.root, "other_saves"))
        if (cJSON_IsObject(other)) LoadLine(other, out.others.emplace_back());
    return Loaded::ok;
}

void AddNumber(cJSON* to, const char* key, double v) { cJSON_AddNumberToObject(to, key, std::isfinite(v) ? v : 0); }

void AddNumbers(cJSON* list, std::initializer_list<double> numbers) {
    for (const double v : numbers) cJSON_AddItemToArray(list, cJSON_CreateNumber(v));
}
cJSON* AddList(cJSON* to) {
    cJSON* const list = cJSON_CreateArray();
    cJSON_AddItemToArray(to, list);
    return list;
}

void FormatLine(cJSON* top, const Line& s) {
    AddNumber(top, "created", static_cast<double>(s.created));
    cJSON* play = cJSON_AddObjectToObject(top, "play");
    AddNumber(play, "seconds", static_cast<double>(s.seconds));
    AddNumber(play, "sessions", s.sessions);
    AddNumber(play, "seeded_seconds", static_cast<double>(s.seeded_seconds));
    AddNumber(play, "seeded_sessions", s.seeded_sessions);
    AddNumber(play, "first", static_cast<double>(s.first));
    AddNumber(play, "last", static_cast<double>(s.last));
    cJSON* days = cJSON_AddArrayToObject(play, "days");
    for (const std::int32_t day : s.Days()) cJSON_AddItemToArray(days, cJSON_CreateNumber(day));
    if (s.cheats_first) {
        cJSON* cheats = cJSON_AddObjectToObject(top, "cheats");
        AddNumber(cheats, "first", static_cast<double>(s.cheats_first));
        AddNumber(cheats, "last", static_cast<double>(s.cheats_last));
        AddNumber(cheats, "sessions", s.cheats_sessions);
    }
    cJSON_AddStringToObject(top, "save_mark", s.save_mark.c_str());
    if (!s.save_ids.empty()) {
        cJSON* ids = cJSON_AddArrayToObject(top, "save_ids");
        for (const KeptSave& id : s.save_ids) {
            cJSON* const one = AddList(ids);
            cJSON_AddItemToArray(one, cJSON_CreateString(id.id.c_str()));
            AddNumbers(one, {1.0 * id.at.branch, 1.0 * id.at.step, static_cast<double>(id.seconds), 1.0 * id.sessions});
        }
    }
    AddNumber(top, "step", s.now.step);
    if (!s.branches.empty()) {
        AddNumber(top, "branch", s.now.branch);
        cJSON* branches = cJSON_AddArrayToObject(top, "branches");
        for (const Point& began : s.branches) AddNumbers(AddList(branches), {1.0 * began.branch, 1.0 * began.step});
        cJSON* days_in = cJSON_AddArrayToObject(top, "days_in");
        for (const auto& [day, branch, step] : s.days) AddNumbers(AddList(days_in), {1.0 * day, 1.0 * branch, 1.0 * step});
    }
    if (s.save_id_open) cJSON_AddBoolToObject(top, "save_id_open", true);
    if (s.untold) AddNumber(top, "untold", s.untold);
    cJSON* all = cJSON_AddObjectToObject(top, "achievements");
    for (const auto& [id, k] : s.known) {
        cJSON* a = cJSON_AddObjectToObject(all, id.c_str());
        AddNumber(a, "looked", static_cast<double>(k.looked));
        AddNumber(a, "value", k.value);
        AddNumber(a, "target", k.target);
        if (k.earned == 0 && !k.seen.empty()) {
            cJSON* seen = cJSON_AddArrayToObject(a, "seen");
            for (const std::string& value : k.seen) cJSON_AddItemToArray(seen, cJSON_CreateString(value.c_str()));
        }
        if (k.earned == 0 && !k.open.empty()) cJSON_AddStringToObject(a, "open", k.open.c_str());
        if (k.earned == 0 && !k.wrong_build.empty()) {
            cJSON_AddStringToObject(a, "wrong_build", k.wrong_build.c_str());
            cJSON_AddStringToObject(a, "wrong_rule", k.wrong_rule.c_str());
        }
        if (k.earned == 0) continue;
        AddNumber(a, "earned", static_cast<double>(k.earned));
        cJSON_AddStringToObject(a, "source", Name(k.source));
        cJSON_AddBoolToObject(a, "existing", k.existing);
        AddNumber(a, "before", k.before);
        for (const auto& [key, from] : {std::pair{"origin", &k.origin}, {"when", &k.when}, {"rule", &k.rule}, {"list", &k.list},
                                        {"app", &k.app}, {"game", &k.game}, {"build", &k.build}})
            cJSON_AddStringToObject(a, key, from->c_str());
        cJSON_AddBoolToObject(a, "modified", k.modified);
        AddNumber(a, "session", k.session);
        if (k.unverified) cJSON_AddBoolToObject(a, "unverified", true);
        if (k.after_cheats) cJSON_AddBoolToObject(a, "after_cheats", true);
        if (k.at.branch) AddNumber(a, "branch", k.at.branch);
        if (k.at.step) AddNumber(a, "step", k.at.step);
        if (!k.again.empty()) {
            cJSON* again = cJSON_AddArrayToObject(a, "again");
            for (const Again& more : k.again) AddNumbers(AddList(again), {1.0 * more.at.branch, 1.0 * more.at.step, static_cast<double>(more.time), more.after_cheats ? 1.0 : 0.0});
        }
        if (!k.proof.empty()) cJSON_AddStringToObject(a, "proof", k.proof.c_str());
    }
}

std::string FormatState(const State& s, const ListFacts& lists, const std::string& user, std::uint64_t title) {
    const Json root{cJSON_CreateObject()};
    cJSON* const top = root.root;
    AddNumber(top, "format", 1);
    cJSON_AddStringToObject(top, "title", Hex(BaseTitle(title)).c_str());
    cJSON_AddStringToObject(top, "user", user.c_str());
    cJSON* list = cJSON_AddObjectToObject(top, "list");
    cJSON_AddStringToObject(list, "name", lists.name.c_str());
    if (!lists.sha256.empty()) {
        cJSON_AddStringToObject(list, "commit", kListsCommit);
        cJSON_AddStringToObject(list, "sha256", lists.sha256.c_str());
    }
    if (!lists.own_sha256.empty()) cJSON_AddStringToObject(list, "own_sha256", lists.own_sha256.c_str());
    if (!lists.memory_sha256.empty()) cJSON_AddStringToObject(list, "memory_sha256", lists.memory_sha256.c_str());
    if (!s.key_tried.empty()) cJSON_AddStringToObject(top, "key_tried", s.key_tried.c_str());
    cJSON_AddStringToObject(top, "build", s.build.c_str());
    FormatLine(top, s);
    if (!s.others.empty()) {
        cJSON* others = cJSON_AddArrayToObject(top, "other_saves");
        for (const Line& other : s.others) {
            cJSON* node = cJSON_CreateObject();
            FormatLine(node, other);
            cJSON_AddItemToArray(others, node);
        }
    }
    return Print(top) + "\n";
}

} // namespace
} // namespace Eden::Achievements
