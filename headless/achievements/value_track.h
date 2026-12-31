// SPDX-License-Identifier: GPL-3.0-or-later
// What a value of the game's memory has to do before a memory rule believes it. For achievements.cpp alone, after
// TrophyNX's rules.h.
#pragma once
#include <algorithm>
#include <cmath>

namespace Eden::Achievements {
namespace {
using namespace TrophyNx;

// A memory rule's value: enough when it reaches `target`, impossible above `limit`.
struct Counter {
    mem::ValType type = mem::ValType::U32;
    mem::Address address;
    double target = 1;
    double upper = HUGE_VAL; // the rule's own
    double limit = HUGE_VAL; // of all rules on this address, and "all 50"
    bool complete = false;   // the limit is a rule's goal, "all 50" or a full purse: that very number says something
    // In one block of memory with the other: the same pointers, a few bytes apart.
    bool Beside(const Counter& other) const {
        const auto &a = address.offsets, &b = other.address.offsets;
        return address.region == other.address.region && a.size() == b.size() && !a.empty() && std::equal(a.begin(), a.end() - 1, b.begin()) &&
               std::abs(a.back() - b.back()) <= 0x100;
    }
};

// What a value did, one look a second. The memory of a game that starts holds anything, and an address that is wrong
// holds something else for good; a value that is saved is there at once when the save is loaded. So to count,
//   - it was below the goal before in this session, for ten looks in a row,
//   - everything after that is from when the game is in play,
//   - it has met the goal for half a minute, a minute after the last jump (more than a tenth of the goal or of itself, at
//     once: a loaded save, a reward, or memory that is used for something else) and the last impossible value,
//   - it stood still in at least half of the looks (a clock does not), and one of these shows that it counts something:
//       counts    it changed in small steps, three times or more, since the jump
//       crossed   it stood below the goal for a minute, and a small step took it there
//       complete  it is exactly all there is ("all 50")
// A value that jumped past its goal and does not move is not believed: it could be anything.
struct Track {
    static constexpr int kBelow = 10, kHold = 30, kSettle = 60, kWrong = 120;
    const Counter* counter = nullptr;
    double value = 0, below_value = 0, seen = 0;
    bool any = false, was_below = false, crossed = false, wrong = false, unread = true;
    int below = 0;                              // looks in a row
    int looks = 0, steps = 0, held = 0;         // since the last jump, in play
    int since_impossible = kSettle, impossible = 0, impossible_ever = 0; // looks; in a row and in all, in play
    int looks_in_play = 0, jumps = 0;

    void Look(double now, bool in_play) {
        unread = false;
        seen = now;
        looks_in_play += in_play;
        if (now < 0 || now > counter->limit) {
            impossible += in_play;
            impossible_ever += in_play;
            since_impossible = looks = steps = held = below = 0;
            any = crossed = false;
            return;
        }
        impossible = 0;
        if (since_impossible < kSettle) ++since_impossible;
        const double change = std::abs(now - value);
        if (!any || change > std::max(2.0, std::max(counter->target, value) / 10)) {
            jumps += any && in_play;
            looks = steps = held = 0;
            crossed = false;
        } else if (change > 0) {
            ++steps;
            if (value > 0 && value < counter->target && now >= counter->target) crossed = looks >= kSettle;
        }
        any = true;
        value = now;
        if (in_play) ++looks;
        else looks = steps = 0;
        if (now < counter->target) {
            held = 0;
            crossed = false;
            below_value = now;
            was_below |= ++below >= kBelow;
        } else {
            below = 0;
            held = in_play ? held + 1 : 0; // (past the rule's own upper limit too, when another rule on this value goes further)
        }
    }
    bool Settled() const { return any && !unread && looks >= kSettle && since_impossible >= kSettle; }
    const char* Proof() const {
        if (!Settled() || !was_below || held < kHold || steps * 2 > looks) return nullptr;
        return counter->complete && value == counter->limit ? "complete" : crossed ? "crossed" : steps >= 3 ? "counts" : nullptr;
    }
    // Impossible for two minutes of play, or jumping about in a quarter of the looks.
    bool Wrong() const { return impossible >= kWrong || (looks_in_play >= kWrong && jumps * 4 > looks_in_play); }
};

} // namespace
} // namespace Eden::Achievements
