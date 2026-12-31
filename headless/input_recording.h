// SPDX-License-Identifier: GPL-3.0-or-later
// Records what the controllers send a game, and plays it back in a later run (input_tape.h says how).
//
//   EDEN_INPUT_RECORD=<file>   every change of every controller (a person's and the test tool's alike), and
//                              small pictures of the scenes a replay waits for
//   EDEN_INPUT_REPLAY=<file>   that input instead of the controllers'; with EDEN_INPUT_RECORD the run is
//                              recorded as well (also what comes after the replay)
// A name without a folder is taken in /data/Tengu/logs. Both are off when the switch is not set.
//
// A replay ends at the end of its recording, when the game no longer shows the recorded scenes, or when
// somebody presses something: a controller, or a command of the test tool. The controllers then play on.
// logs/input-replay.txt says at any time how far it is, stderr.log (EDEN_INPUT_REPLAY) how it ended.
//
// The pad (pad.cpp) asks here on the thread that reads the controllers. The pictures, the search for scenes and
// all writing are on a thread of this module's own; the game's and the renderer's threads never come here.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>
#include "ps5_pad.hpp"

namespace Eden::InputRecording {
// A picture of the game: kPictureW x kPictureH BGRA (input_tape.h), and when it was presented (steady clock).
struct Picture {
    std::vector<std::uint8_t> bgra;
    std::uint64_t time_ns = 0;
};
struct Session {
    std::uint64_t title = 0;
    std::string game_version, emulator_version, game_file;
    std::function<bool(Picture&)> next_picture; // the oldest not yet taken, false: none. Empty: no pictures
};
// Begins what the switches ask for, before the game's first frame; End when the game stops.
void Begin(Session session);
void End();

namespace detail {
extern std::atomic<bool> on;
bool PassOn(std::size_t player, std::span<const ps5::pad::Data> samples);
void PlayOn(const std::function<void(std::size_t, const ps5::pad::Data&)>& consume, const std::function<void(std::size_t)>& restart_motion);
} // namespace detail

// A controller's samples on their way to the game: recorded; false while a replay plays (they stop here).
inline bool Pass(std::size_t player, std::span<const ps5::pad::Data> samples) {
    return !detail::on.load(std::memory_order_relaxed) || detail::PassOn(player, samples);
}
// Gives the input that is due to `consume`, once each time the controllers are read. restart_motion(player):
// the motion that follows is timed by another clock.
inline void Play(const std::function<void(std::size_t, const ps5::pad::Data&)>& consume, const std::function<void(std::size_t)>& restart_motion) {
    if (detail::on.load(std::memory_order_relaxed)) detail::PlayOn(consume, restart_motion);
}
// Moves the second-generation small controller's mouse sensors as the test tool asked (JcmsInput::Move), and records it.
void MoveMouse(std::size_t player, std::uint32_t hands, bool surface, int dx, int dy);
} // namespace Eden::InputRecording
