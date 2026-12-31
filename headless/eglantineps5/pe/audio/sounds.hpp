// EglantinePS5 - Launcher sound cues and the loaded sound bank.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/audio/mixer.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pe::audio
{

// What the launcher asks to hear; the frontend plays the frame's cues.
enum class Cue : std::uint8_t
{
    focus,       // the highlight moved
    select,      // a choice confirmed
    back,        // a screen closed
    page,        // a list jumped a page
    toggle,      // a switch or option changed
    slider,      // a level moved one step
    open,        // a screen opened
    modal_open,  // a dialog rose
    modal_close, // a dialog closed
    error,       // the action is not available
    saved,       // a setting was stored
    launch,      // a game starts
    welcome,     // the launcher appeared for the first time
    resume,      // the launcher appeared again after a game
    notify,      // a message needs attention
    boundary,    // a move went past the end of a list (only a set with a recording plays it)
    count,
};
constexpr std::size_t kCueCount = static_cast<std::size_t>(Cue::count);

const char *cue_name(Cue cue);

// A cue as it was asked for. The sounds need only the cue; the controller's rumble (cue_feel.hpp)
// tells its patterns apart by the rest.
struct CueEvent
{
    CueEvent(Cue value, int direction = 0, bool by_press = false)
        : cue(value), way(static_cast<std::int8_t>(direction)), pressed(by_press)
    {
    }
    // Another sound for the same event.
    CueEvent &operator=(Cue value)
    {
        cue = value;
        return *this;
    }
    operator Cue() const
    {
        return cue;
    }

    Cue cue;
    std::int8_t way; // a move: -1 left or up, 1 right or down; a toggle: 1 on, -1 off, 0 neither;
                     // a slider: its direction, 2 or -2 when it is at its end now
    bool pressed;    // while the player's press was handled (not something that came by itself)
};

// Recorded cues: "<name>_NN.wav" (NN from 01) in one folder, 48 kHz PCM. Each
// play takes the next variation with a slight pitch change, so repeated moves
// do not sound mechanical. A cue without a recording plays a short synthesized tone (the
// boundary bump plays nothing: a set that has none stays silent at the end of a list).
class SoundBank
{
  public:
    // Returns the number of files loaded; errors name the rejected ones.
    int load(const std::string &directory, std::vector<std::string> *errors = nullptr);
    void play(Mixer &mixer, Cue cue);
    bool has_recording(Cue cue) const
    {
        return cue < Cue::count && !sets_[static_cast<std::size_t>(cue)].empty();
    }

  private:
    struct Sound
    {
        std::vector<float> samples;
        Clip clip;
    };
    std::vector<std::unique_ptr<Sound>> sets_[kCueCount];
    std::size_t next_[kCueCount]{};
    std::uint32_t jitter_state_ = 0x9e3779b9u;
};

} // namespace pe::audio
