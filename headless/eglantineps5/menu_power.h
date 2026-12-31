// EglantinePS5 - How often the menu looks at its page and draws it: as seldom as nobody can tell.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Awake (a press in the last second, or much of the picture moving): 60 looks a second. Resting: 30, for what moves by
// itself (a figure breathing, an arrow nodding). Left alone for five minutes: 10. Behind the PS5's own screens: 4, and
// nothing is drawn. While it rests the controller is still asked every 4 ms, and a press is looked at there and then: it
// shows no later than at 60. A page that looks the same as before is not drawn at all.
//
// Switches (env.txt, the author's list of switches), each to be measured alone:
//   EDEN_MENU_SAME=0      draw a page again though nothing changed
//   EDEN_MENU_PARTS=0     draw all of it though only a part changed (pe/gfx/kept_screen.hpp)
//   EDEN_MENU_IDLE_FPS=N  looks a second while resting: 60, 30, 20, 15 (60: it never rests)
//   EDEN_MENU_AWAY=0      no slower when left alone or behind the PS5's own screens
#pragma once

#include "pe/core/frame_pace.hpp"
#include "pe/gfx/kept_screen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Eden {

class MenuPower {
public:
    struct Settings {
        bool same = true, parts = true, away = true;
        int idle_fps = 30;
    };
    static constexpr double kFrame = pe::FramePace::kFrame;
    static constexpr double kAwake = 1.0;       // s after a press
    static constexpr double kMoves = 0.4;       // s after a picture that changed a lot
    static constexpr double kAlone = 5 * 60.0;  // s without a press
    static constexpr double kLeast = 1.0;       // s: a picture at least so often (the console wants to hear of the app)
    static constexpr int kMuch = 16;            // shapes: more than an arrow, a figure or a light

    static Settings Read() {
        const auto on = [](const char* name) {
            const char* value = std::getenv(name);
            return value == nullptr || value[0] != '0';
        };
        Settings settings{on("EDEN_MENU_SAME"), on("EDEN_MENU_PARTS"), on("EDEN_MENU_AWAY"), 30};
        if (const char* value = std::getenv("EDEN_MENU_IDLE_FPS"); value != nullptr && std::atoi(value) >= 10)
            settings.idle_fps = std::min(std::atoi(value), 60);
        return settings;
    }

    explicit MenuPower(const Settings& settings = Read()) : settings_(settings) {}

    // The player did something, or something else wants every picture (a test's script, the start animation).
    void Input(double now) { input_ = now; }
    void Covered(bool covered) { covered_ = covered && settings_.away; }
    bool IsCovered() const { return covered_; }

    // Display frames from one look to the next, now.
    int Apart(double now) const {
        if (covered_) return 15;
        if (now - input_ < kAwake || now < moves_until_) return 1;
        if (settings_.away && now - input_ > kAlone) return 6;
        return std::max(1, 60 / settings_.idle_fps);
    }
    // What FramePace is to expect of a look `measured` s after the one before: a press may have come early.
    int Expected(double now, double measured) const {
        return std::clamp(static_cast<int>(std::lround(measured / kFrame)), 1, Apart(now));
    }

    // Whether the page just laid out is to be drawn. `must`: whatever it looks like.
    bool Shows(double now, const pe::gfx::KeptScreen::Change& change, bool must) {
        const bool much = change.any && change.instances > kMuch;
        if (much && much_before_) moves_until_ = now + kMoves;  // (once is a number that changed)
        much_before_ = much;
        const bool shows = must || now - shown_ >= kLeast || (!covered_ && (change.any || !settings_.same));
        if (shows) shown_ = now;
        return shows;
    }
    bool Parts() const { return settings_.parts; }

    // When the next look is due, after one that began at `start` and ended (its picture on the display, if it was drawn) at
    // `done`. A picture drawn while awake: at once, the display has waited already. While resting: a little after the
    // display's next frame began, so that the picture is there for the one after it.
    double Next(double start, double done, bool drawn) const {
        const int apart = Apart(done);
        const double whole = start + apart * kFrame;
        if (!drawn) return whole;
        return apart == 1 ? done : std::max(whole - 0.12 * kFrame, done + (apart - 0.8) * kFrame);
    }

private:
    Settings settings_;
    double input_ = 0.0, moves_until_ = 0.0, shown_ = -10.0;
    bool covered_ = false, much_before_ = false;
};

} // namespace Eden
