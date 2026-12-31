// SPDX-License-Identifier: GPL-3.0-or-later
// Tracks whose list of what the game has to load beforehand lacks an object that is placed on them: the game then uses a
// model it never loaded, and crashes, on the console it was made for too. A track is a *_muunt.byaml: Obj (what is
// placed, by number), MapObjIdList (those numbers, each once) and MapObjResList (the names of what is loaded).
//
// Which name belongs to a number is learnt from the other tracks that are installed for the game. It is said only where
// nothing else explains it:
//   - every other track that places the number loads the name, and no other track loads it;
//   - no second number on all of those tracks could be the reason;
//   - the number is one of the objects that act by themselves (1000 to 1999). The names of scenery and skies are left
//     out of tracks that run well;
//   - the game's own table (objflow.byaml) says so too. Where that cannot be read: at least kCourses different tracks
//     say it, among kTracks or more.
// With the table fewer tracks will do (ByTable): one other that loads the name, and none that places the number without
// it. The table itself is only believed when nearly all of the tracks are as it says.
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "byaml_lists.h"

namespace Eden::Tracks {

inline constexpr std::string_view kPlaced = "Obj", kNumbers = "MapObjIdList", kNames = "MapObjResList";
inline constexpr std::uint32_t kFirst = 1000, kLast = 1999;
inline constexpr std::size_t kCourses = 3, kTracks = 100;
inline constexpr std::size_t kFewest = 20, kOneIn = 10; // ByTable: of so many tracks, one in ten may differ from it

struct Track {
    std::string course; // its folder: the variants of one count once
    std::set<std::uint32_t> placed, numbers;
    std::set<std::string> names;
};
inline bool IsTrack(std::string_view file) { return file.ends_with("_muunt.byaml"); }

inline std::optional<Track> Read(const Byaml::File& file, std::string course) {
    if (!file.Whole()) return std::nullopt;
    const auto placed = file.Get(file.Root(), kPlaced), numbers = file.Get(file.Root(), kNumbers), names = file.Get(file.Root(), kNames);
    if (!placed || !numbers || !names || !placed->List() || !numbers->List() || !names->List()) return std::nullopt;
    Track track{std::move(course), {}, {}, {}};
    for (std::size_t i = 0; i < file.Count(*placed); ++i)
        if (const auto number = file.Get(file.At(*placed, i), "ObjId"); number && number->Number()) track.placed.insert(number->value);
    for (std::size_t i = 0; i < file.Count(*numbers); ++i)
        if (const Byaml::Node number = file.At(*numbers, i); number.Number()) track.numbers.insert(number.value);
    for (std::size_t i = 0; i < file.Count(*names); ++i)
        if (const auto name = file.Text(file.At(*names, i))) track.names.emplace(*name);
    return track;
}

// The game's table: the names each number needs.
using Table = std::map<std::uint32_t, std::set<std::string>>;
inline std::optional<Table> ReadTable(const Byaml::File& file) {
    if (!file.Whole() || !file.Root().List()) return std::nullopt;
    Table table;
    for (std::size_t i = 0; i < file.Count(file.Root()); ++i) {
        const Byaml::Node entry = file.At(file.Root(), i);
        const auto number = file.Get(entry, "ObjId"), names = file.Get(entry, "ResName");
        if (!number || !number->Number() || !names || !names->List()) continue;
        std::set<std::string>& of = table[number->value];
        for (std::size_t n = 0; n < file.Count(*names); ++n)
            if (const auto name = file.Text(file.At(*names, n))) of.emplace(*name);
    }
    return table.empty() ? std::nullopt : std::optional(std::move(table));
}

struct Missing {
    std::size_t track = 0;
    std::uint32_t number = 0;
    std::string name;
    std::size_t courses = 0; // that say so
};

// Equal ones, of the same mod installed twice, are one.
inline std::vector<std::vector<std::size_t>> Different(const std::vector<Track>& tracks) {
    std::vector<std::vector<std::size_t>> same;
    std::map<std::tuple<std::set<std::uint32_t>, std::set<std::uint32_t>, std::set<std::string>>, std::size_t> known;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto [at, fresh] = known.try_emplace({tracks[i].placed, tracks[i].numbers, tracks[i].names}, same.size());
        if (fresh) same.emplace_back();
        same[at->second].push_back(i);
    }
    return same;
}

// What the tracks alone tell, from one other course on.
inline std::vector<Missing> Suspects(const std::vector<Track>& tracks) {
    const std::vector<std::vector<std::size_t>> same = Different(tracks);
    const auto track = [&](std::size_t i) -> const Track& { return tracks[same[i].front()]; };
    std::map<std::uint32_t, std::set<std::size_t>> placing;
    std::map<std::string, std::set<std::size_t>> loading;
    for (std::size_t i = 0; i < same.size(); ++i) {
        for (const std::uint32_t number : track(i).placed) placing[number].insert(i);
        for (const std::string& name : track(i).names) loading[name].insert(i);
    }
    std::vector<Missing> found;
    for (const auto& [name, those] : loading) {
        std::set<std::string> courses;
        std::set<std::uint32_t> placed = track(*those.begin()).placed, reasons;
        std::set_union(placed.begin(), placed.end(), track(*those.begin()).numbers.begin(), track(*those.begin()).numbers.end(),
                       std::inserter(reasons, reasons.end()));
        for (const std::size_t i : those) {
            courses.insert(track(i).course);
            std::erase_if(placed, [&](std::uint32_t number) { return !track(i).placed.contains(number); });
            std::erase_if(reasons, [&](std::uint32_t number) { return !track(i).placed.contains(number) && !track(i).numbers.contains(number); });
        }
        for (const std::uint32_t number : placed) {
            const std::set<std::size_t>& all = placing[number];
            if (number < kFirst || number > kLast || all.size() != those.size() + 1) continue;
            const std::size_t lacks = *std::find_if(all.begin(), all.end(), [&](std::size_t i) { return !those.contains(i); });
            if (!std::all_of(reasons.begin(), reasons.end(), [&](std::uint32_t reason) {
                    return track(lacks).placed.contains(reason) || track(lacks).numbers.contains(reason);
                }) ||
                std::count_if(placed.begin(), placed.end(), [&](std::uint32_t other) { return placing[other] == all; }) != 1)
                continue;
            for (const std::size_t i : same[lacks]) found.push_back({i, number, name, courses.size()});
        }
    }
    return found;
}

// What is certain of it. table: the game's, for a track (a mod may bring its own); null: it cannot be read.
inline std::vector<Missing> Certain(const std::vector<Track>& tracks, std::vector<Missing> suspects,
                                    const std::function<const Table*(std::size_t)>& table) {
    std::erase_if(suspects, [&](const Missing& one) {
        const Table* const has = table(one.track);
        if (!has) return one.courses < kCourses || tracks.size() < kTracks;
        const auto entry = has->find(one.number);
        return entry == has->end() || !entry->second.contains(one.name);
    });
    return suspects;
}

// What the table and the tracks tell together.
inline std::vector<Missing> ByTable(const std::vector<Track>& tracks, const std::function<const Table*(std::size_t)>& table) {
    const std::vector<std::vector<std::size_t>> same = Different(tracks);
    std::map<std::pair<std::uint32_t, std::string>, std::pair<std::set<std::string>, std::vector<std::size_t>>> found; // who has it, who lacks it
    std::size_t other = 0;
    for (std::size_t i = 0; i < same.size(); ++i) {
        const Track& track = tracks[same[i].front()];
        const Table* const has = table(same[i].front());
        bool differs = false;
        for (const std::uint32_t number : track.placed) {
            const auto entry = has && number >= kFirst && number <= kLast ? has->find(number) : Table::const_iterator{};
            if (!has || number < kFirst || number > kLast || entry == has->end()) continue;
            for (const std::string& name : entry->second) {
                auto& [with, without] = found[{number, name}];
                if (track.names.contains(name)) with.insert(track.course);
                else without.push_back(i), differs = true;
            }
        }
        other += differs ? 1 : 0;
    }
    std::vector<Missing> out;
    if (same.size() < kFewest || other * kOneIn > same.size()) return out;
    for (const auto& [what, who] : found)
        if (who.second.size() == 1 && !who.first.empty())
            for (const std::size_t i : same[who.second.front()]) out.push_back({i, what.first, what.second, who.first.size()});
    return out;
}

// The track with those in its lists. Empty: it could not be made, or would hold anything else that differs.
inline Byaml::Bytes Mended(const Byaml::File& file, const std::vector<std::string>& names, const std::vector<std::uint32_t>& numbers) {
    const auto before = Read(file, {});
    if (!before || names.empty()) return {};
    std::vector<std::uint32_t> more;
    for (const std::uint32_t number : numbers)
        if (!before->numbers.contains(number)) more.push_back(number);
    Byaml::Bytes made = file.With(kNames, names, kNumbers, more);
    const Byaml::File result(made);
    const auto after = Read(result, {});
    if (!after || !result.Sorted() || !Byaml::File::Same(file, result, {kNames, kNumbers})) return {};
    std::set<std::string> all = before->names;
    all.insert(names.begin(), names.end());
    std::set<std::uint32_t> every = before->numbers;
    every.insert(numbers.begin(), numbers.end());
    return after->names == all && after->numbers == every && after->placed == before->placed ? made : Byaml::Bytes{};
}

} // namespace Eden::Tracks
