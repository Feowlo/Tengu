// SPDX-License-Identifier: GPL-3.0-or-later
// The users' page (player_window.h) over a running game, and the notice that says who is playing when a game starts:
// drawn on the thread that calls Show or Greet, with the launcher's font and theme, into a picture that the Vulkan
// window pass puts over the game's (hud.h, PopupPicture). Nothing is loaded or kept while neither is on the screen.
#pragma once
#include <cstdint>
#include <string>

#include "hud.h"
#include "pe/ui/achievement_card.hpp"
#include "pe/ui/user_page.hpp"

namespace Eden {
struct PlayerHost;
namespace PlayerScreen {
struct Options {
    std::string font;           // the menu's font file
    std::string language;       // the launcher's, for the console's own fonts (names in other scripts)
    bool large_text = false, high_contrast = false, reduce_motion = false;
    std::string theme, accent, surfaces;
    bool darker_colors = false; // the look's dark version
};

void Setup(Options options);    // from the session's thread, before the game runs
// From the session's thread too: this user's notice, for the first three seconds of the game's picture.
void Greet(const std::string& name, const std::string& picture);
void Dismiss();                 // the game ends: no notice any more
bool CanShow();                 // reads the font; false: the page cannot be drawn
void Show(const pe::ui::UserPage& page);
void ShowPreparing(int thousandths, int seconds); // instead of a page: the preparation's progress (prepare_screen.h)
bool Shown();                   // the last picture was taken over (or nothing is being drawn)
void Hide();
// The serials of these pictures have one of these bits, so that the window pass's report finds its way back.
inline constexpr std::uint32_t kSerial = 0x80000000u, kNotice = 0x40000000u;
// The thread that draws the game's picture. Page: while the page is open. Notice: once the loading screen is gone;
// `busy` says that it is up, or was a moment ago, and that an achievement waits.
PopupPicture Page();
PopupPicture Notice(bool loading, bool& busy);
void OnScreen(std::uint32_t serial, bool drawn);
void Attach(PlayerHost& host);  // the drawing parts of the page
} // namespace PlayerScreen
} // namespace Eden
