// SPDX-License-Identifier: GPL-3.0-or-later
// The pop-up over a running game when an achievement is earned (achievements/achievements.h, TakeEvent). A thread
// of its own takes one event at a time, draws the card with the launcher's font and marks into a picture, and plays
// its sound; the Vulkan window pass puts the picture over the frame as it does the overlay (hud.h, PopupPicture).
// The game's threads do nothing for it: while nothing is shown, drawing costs one atomic load.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "hud.h"

namespace Eden::Popup {

struct Options {
    int output_height = 1080;     // of the picture the game is shown in
    bool large_text = false;      // the menu's accessibility switches
    bool high_contrast = false;
    bool reduce_motion = false;   // no slide: the card appears in its place
    std::string theme, accent;    // the menu's
    std::string surfaces;         // and its look
    bool darker_colors = false;   // that one's dark version
    std::string font;             // the menu's font file
    std::string trophies;         // the chosen character's trophies (a picture); empty: the menu's medals
    std::string sound;            // the sound's WAV file; empty: none
    float gain = 0.0f;            // 0..1
    std::function<void()> feel;   // with the sound: the controller's rumble for it; empty: none
};

// From the session's thread, before the achievements begin (what nobody showed before is dropped) and when the game
// ends. Stop without Start does nothing.
void Start(Options options);
void Stop();

// The full screen that is up, which the pop-up never covers.
enum class Wait { none, loading, controllers };
// The thread that draws the game's picture, once a picture.
PopupPicture Next(double now, Wait blocked);
// The window pass, about what Next() returned: it is on a picture width x height (drawn false: it has no room there).
void OnScreen(std::uint32_t serial, bool drawn, std::uint32_t width, std::uint32_t height);

} // namespace Eden::Popup
