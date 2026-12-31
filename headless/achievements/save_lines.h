// SPDX-License-Identifier: GPL-3.0-or-later
// Which save is this? A save can be swapped for another while the app does not see it. What only happens while a game runs
// (reports, values in memory, play time) is in no save: it is kept with the save it was earned in, a Line of the state, and
// shown only while that save is the one that is there. For achievements.cpp alone.
//
// It is told in this order:
//   - what the save holds was seen before (Line::save_ids): that line, surely, at the place in its history where that was
//     last seen. What was earned until then is shown. If there was more after it, it is an older backup: from here on it is
//     a branch (Line::branches), and what came after in the other one returns when that one's save does.
//   - a save the app saw changing goes on: the same line, whatever changed, and what was earned in it stays earned: coins
//     that were spent were there.
//   - otherwise the values of the list's save rules are compared with those each line had last. Another save is only what
//     lost many of them, or lost and gained some at once, or has nothing left. A value counts as lost below half of what
//     it was, so a backup from a little earlier, or a game that went on elsewhere, stays the same save.
//   - when that says nothing (few rules, no reader for the save, nothing known yet), it is the same save: what was earned
//     stays shown rather than being hidden by mistake.
#pragma once
#include "save_files.h"
#include "state_file.h"

namespace Eden::Achievements {
namespace {

constexpr std::size_t kMaxSaveIds = 256; // of a line: the oldest go first

// What the save's files hold, as a hash. A large file by its size, its beginning and its end. Empty: not all could be read.
std::string SaveId(SaveFiles& source, const std::vector<std::string>& names) {
    constexpr std::uint64_t kAll = 4u << 20, kPart = 1u << 20;
    std::uint64_t hash = 1469598103934665603ull;
    const auto add = [&hash](const void* data, std::size_t bytes) {
        const auto* at = static_cast<const std::uint8_t*>(data);
        for (; bytes >= 8; at += 8, bytes -= 8) {
            std::uint64_t word;
            std::memcpy(&word, at, 8);
            hash = (hash ^ word) * 1099511628211ull;
            hash ^= hash >> 32;
        }
        for (; bytes != 0; ++at, --bytes) hash = (hash ^ *at) * 1099511628211ull;
    };
    std::vector<std::uint8_t> part;
    bool any = false;
    for (const std::string& name : names) {
        std::uint64_t size = 0;
        if (!source.fileSize(name, size)) continue;
        any = true;
        add(name.data(), name.size());
        add(&size, sizeof(size));
        const bool all = size <= kAll;
        for (const std::uint64_t at : {std::uint64_t{0}, size - std::min(size, kPart)}) {
            part.resize(static_cast<std::size_t>(all ? size : kPart));
            if (!part.empty() && !source.readAt(name, all ? 0 : at, part.data(), part.size())) return {};
            add(part.data(), part.size());
            if (all) break;
        }
    }
    return any ? Hex(hash) : std::string{};
}

// That the save holds this now, with all that was earned until now. `during`: read while the game runs. Only the last of
// those is kept: there is one every few seconds.
void KeepSaveId(Line& line, const std::string& id, bool during) {
    if (id.empty()) return;
    if (line.save_id_open && !line.save_ids.empty()) line.save_ids.pop_back();
    std::erase_if(line.save_ids, [&id](const KeptSave& kept) { return kept.id == id; });
    line.save_ids.push_back({id, line.now, line.seconds, line.sessions});
    ++line.now.step;
    if (line.save_ids.size() > kMaxSaveIds) line.save_ids.erase(line.save_ids.begin());
    line.save_id_open = during;
}

// The save rules' values now beside those of a line.
struct Difference {
    int had = 0, lost = 0, gained = 0, left = 0;
    bool AnotherSave() const {
        return (lost >= 3 && lost * 2 >= had) || (lost >= 3 && gained >= 3 && lost * 4 >= had) || (had >= 2 && left == 0);
    }
};
Difference Compare(const Line& line, const std::vector<Achievement>& now) {
    Difference d;
    for (const Achievement& a : now) {
        const double value = std::isfinite(a.value) ? a.value : 0;
        d.left += value > 0;
        const auto known = line.known.find(a.id);
        const double before = known != line.known.end() && known->second.looked ? known->second.value : 0;
        d.had += before > 0;
        d.lost += before > 0 && value < before / 2;
        d.gained += value > 0 && value > before * 2;
    }
    return d;
}

// The line of the save that was found changed: -1 the current one, else an index into state.others; its size: a new one.
int WhichLine(const State& state, const std::vector<Achievement>& now, const std::string& id) {
    const auto holds = [&id](const Line& line) {
        return !id.empty() && std::any_of(line.save_ids.begin(), line.save_ids.end(), [&id](const KeptSave& kept) { return kept.id == id; });
    };
    const int others = static_cast<int>(state.others.size());
    if (holds(state)) return -1;
    for (int i = others - 1; i >= 0; --i) // (the one that went last is the last)
        if (holds(state.others[static_cast<std::size_t>(i)])) return i;
    // (A state of before there were lines: nothing says that its save was ever another.)
    if (state.HasSave() && state.save_ids.empty()) return -1;
    int best = -1;
    Difference nearest;
    for (int i = others - 1; i >= 0; --i) {
        const Line& line = state.others[static_cast<std::size_t>(i)];
        const Difference d = Compare(line, now);
        if (!line.HasSave() || d.AnotherSave() || (state.HasSave() && d.had < 3)) continue;
        if (best < 0 || d.lost + d.gained < nearest.lost + nearest.gained) best = i, nearest = d;
    }
    if (!state.HasSave()) return best; // (there was no save: one that was here before is back, or this is its first)
    const Difference here = Compare(state, now);
    const int apart = here.lost + here.gained;
    if (!here.AnotherSave() && !(best >= 0 && apart >= 3 && (nearest.lost + nearest.gained) * 2 < apart)) return -1;
    return best >= 0 ? best : others;
}

// Makes that line the current one. What was there is kept beside it.
void GoToLine(State& state, int which, std::int64_t now) {
    if (which < 0) return;
    Line next;
    next.created = now;
    if (static_cast<std::size_t>(which) < state.others.size()) {
        next = std::move(state.others[static_cast<std::size_t>(which)]);
        state.others.erase(state.others.begin() + which);
    }
    Line& here = state;
    if (!here.Blank()) state.others.push_back(std::move(here));
    here = std::move(next);
}

// The save holds what it held before: the line goes back to there. The last content of a branch is where that one goes on;
// at an earlier one a new branch begins. False: it is where it was, or was never seen.
bool GoToContent(Line& line, const std::string& id) {
    const auto kept = std::find_if(line.save_ids.begin(), line.save_ids.end(), [&id](const KeptSave& k) { return k.id == id; });
    if (id.empty() || kept == line.save_ids.end()) return false;
    const bool last = std::none_of(line.save_ids.begin(), line.save_ids.end(),
                                   [&](const KeptSave& k) { return k.at.branch == kept->at.branch && k.at.step > kept->at.step; });
    if (last && kept->at.branch == line.now.branch) return false;
    if (!last) line.branches.push_back(kept->at);
    line.now.branch = last ? kept->at.branch : static_cast<int>(line.branches.size());
    line.seconds = kept->seconds;
    line.sessions = kept->sessions;
    // What only a running game shows is one step short of being earned again.
    for (auto& [name, k] : line.known)
        if (k.earned && k.source != Source::save && !line.Earned(k)) k.value = std::min(k.value, k.before);
    return true;
}

// No save is there: the line of when there was none.
void GoToNoSave(State& state, std::int64_t now) {
    if (!state.HasSave()) return;
    int which = static_cast<int>(state.others.size());
    for (std::size_t i = 0; i < state.others.size(); ++i)
        if (!state.others[i].HasSave()) which = static_cast<int>(i);
    GoToLine(state, which, now);
}

} // namespace
} // namespace Eden::Achievements
