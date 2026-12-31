// SPDX-License-Identifier: GPL-3.0-or-later
// The guest controller applet (a game's "connect controllers" screen) without a UI. Eden's default
// connects only the game's minimum player count, which disconnects a second player whenever a game
// asks; this connects one player per PS5 controller in use, within the game's limits, with the
// same controller style priority (Pro Controller, the pair of small controllers, a single one, handheld).
// A game that asks for more players than there are controllers gets no answer until there are
// enough: a screen over the game says so (PadAsk; EDEN_PAD_SCREEN=0 connects them all as before,
// and a game that got players without a controller waited for them for ever).
#pragma once
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include "common/settings.h"
#include "core/frontend/applets/controller.h"
#include "devices.h"
#include "diagnostics.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "pad_screen.h"

namespace Eden {
// The controller a player gets for what the game allows (hid_core/npad_style_choice.h): a Pro
// Controller, else a pair of small controllers, else single small controllers (a left one for players 1 and 3 and a right
// one for 2 and 4 when the game takes both), else the handheld for player 1. A game that takes only the handheld gets it in
// Docked mode too, and a game that names none of these gets a Pro Controller: an answer the game
// may refuse (it then shows its screen again), where no answer left it waiting for ever. Nothing
// only for the players after the first of a handheld-only game.
//
// A game's own Controller type (Library > Game settings > Controls, settings_store.h
// kControllerKeys) goes first when the game takes it: some games take a Pro Controller and then
// do not work with it. -1 is no choice. Set when a session starts.
inline std::atomic<int> session_controller{-1};

inline std::optional<Core::HID::NpadStyleIndex> ChosenStyle(int controller) {
    using Core::HID::NpadStyleIndex;
    static constexpr NpadStyleIndex kStyles[] = {NpadStyleIndex::Fullkey, NpadStyleIndex::Handheld,
                                                 NpadStyleIndex::JoyconDual, NpadStyleIndex::JoyconLeft,
                                                 NpadStyleIndex::JoyconRight};
    if (controller < 0 || controller >= static_cast<int>(std::size(kStyles))) return std::nullopt;
    return kStyles[controller];
}

// The same choice as Eden's setting for a player, for the start of a session (a Pro Controller
// without one).
inline ::Settings::ControllerType ControllerSetting(int controller) {
    using Type = ::Settings::ControllerType;
    static constexpr Type kTypes[] = {Type::ProController, Type::Handheld, Type::DualJoyconDetached,
                                      Type::LeftJoycon, Type::RightJoycon};
    return controller < 0 || controller >= static_cast<int>(std::size(kTypes)) ? Type::ProController : kTypes[controller];
}

// Whether each player's controller follows what the game takes for the whole session (HIDCore::
// FollowStyles): also when the game changes its styles without asking, or wants a single small controller of
// one player. EDEN_PAD_FOLLOW_STYLES=0: only the game's controller screen chooses, as before.
inline bool FollowStylesEnabled() {
    const char* const value = std::getenv("EDEN_PAD_FOLLOW_STYLES");
    return value == nullptr || *value != '0';
}

// For the start of a session: the player's own type (session_controller) is what every player goes
// back to as soon as the game takes it.
inline void FollowStyles(Core::HID::HIDCore& hid_core) {
    hid_core.FollowStyles(FollowStylesEnabled(),
                          ChosenStyle(session_controller.load()).value_or(Core::HID::NpadStyleIndex::None));
}

// Player 1's DualSense plays the handheld while the game has that one connected. Asked a few times a
// second, as the game may change it without its controller screen.
inline void FollowHandheld(Core::HID::HIDCore& hid_core) {
    if (hid_core.FollowsStyles())
        handheld_in_use = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld)->IsConnected();
}

inline Core::HID::NpadStyleTag StylesOf(const Core::Frontend::ControllerParameters& parameters) {
    Core::HID::NpadStyleTag styles{};
    styles.fullkey.Assign(parameters.allow_pro_controller);
    styles.handheld.Assign(parameters.allow_handheld);
    styles.joycon_dual.Assign(parameters.allow_dual_joycons);
    styles.joycon_left.Assign(parameters.allow_left_joycon);
    styles.joycon_right.Assign(parameters.allow_right_joycon);
    return styles;
}

inline bool TakesStyle(const Core::Frontend::ControllerParameters& parameters, Core::HID::NpadStyleIndex style) {
    return Core::HID::TakesStyle(StylesOf(parameters), style);
}

inline std::optional<Core::HID::NpadStyleIndex> ControllerStyle(
    const Core::Frontend::ControllerParameters& parameters, std::size_t index, int controller = -1) {
    using Core::HID::NpadStyleIndex;
    const auto styles = StylesOf(parameters);
    if (styles.raw == Core::HID::NpadStyleSet::None) return NpadStyleIndex::Fullkey;
    return Core::HID::ChooseNpadStyle(styles, index, ChosenStyle(controller).value_or(NpadStyleIndex::None));
}

// A game's request that waits for more controllers. The game's service thread leaves it here (Open)
// and goes on at once, as with the PS5's keyboard (keyboard_applet.h): the game waits for the
// applet's event as it does on a Switch. The session's input thread, which reads the controllers,
// looks at it on every poll and answers it (Step), so nothing answers once that thread has ended:
// Serve(false) then drops the request and the game is stopped while it waits.
//
// Enough controllers: it goes on by itself after kGoOnAfter, or at once with Cross. Circle goes
// back: the game gets the answer of a Switch's screen left with B (result 2, "cancelled"). A game
// that asks again at once each time gets the old answer after kCancels of them.
class PadAsk {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kGoOnAfter{1500};
    static constexpr std::chrono::seconds kAtOnce{5};
    static constexpr int kCancels = 3;

    static bool Enabled() {
        static const bool enabled = [] {
            const char* const value = std::getenv("EDEN_PAD_SCREEN");
            return value == nullptr || *value != '0';
        }();
        return enabled;
    }

    // The input thread runs (true) or has ended (false).
    void Serve(bool on) {
        std::function<void(bool)> dropped;
        const std::lock_guard lock(mutex);
        serving = on;
        cancels = 0;
        dropped.swap(answer);
        PadScreen::Hide();
    }

    // False: answer the game now, without the screen.
    bool Open(std::size_t needed_, std::size_t pads, std::function<void(bool)> answer_, Clock::time_point now = Clock::now()) {
        const std::lock_guard lock(mutex);
        if (!Enabled() || !serving || answer || !PadScreen::drawable.load()) return false;
        if (now - last_cancel > kAtOnce) cancels = 0;
        if (cancels >= kCancels) {
            last_cancel = now;  // for as long as it keeps asking
            Report("controllers", "The game asked again at once after every \"cancelled\": it gets its players without the screen");
            return false;
        }
        answer = std::move(answer_);
        needed = needed_;
        enough_since.reset();
        cross_held = circle_held = true;  // a button counts once it was seen up
        PadScreen::Show(static_cast<uint32_t>(needed), static_cast<uint32_t>(pads));
        return true;
    }
    bool IsOpen() const { return PadScreen::open.load(std::memory_order_acquire); }

    // From the input thread: the controllers there are, and the buttons down on any of them.
    void Step(std::size_t pads, bool cross, bool circle, Clock::time_point now = Clock::now()) {
        if (!IsOpen()) return;
        std::function<void(bool)> give;
        bool yes = false;
        {
            const std::lock_guard lock(mutex);
            if (!answer) return;
            PadScreen::connected.store(static_cast<uint32_t>(pads), std::memory_order_relaxed);
            const bool cross_pressed = cross && !cross_held, circle_pressed = circle && !circle_held;
            cross_held = cross;
            circle_held = circle;
            if (pads < needed) enough_since.reset();
            else if (!enough_since) enough_since = now;
            if (circle_pressed) {
                ++cancels;
                last_cancel = now;
            } else if (enough_since && (cross_pressed || now - *enough_since >= kGoOnAfter)) {
                yes = true;
                cancels = 0;
            } else {
                return;
            }
            give.swap(answer);
            PadScreen::Hide();
        }
        give(yes);  // unlocked: the game may ask again from inside its answer's wake
    }

    // The game closes the applet itself: its answer is "cancelled", on the thread that closes it.
    void Cancel() {
        std::function<void(bool)> give;
        {
            const std::lock_guard lock(mutex);
            if (!answer) return;
            give.swap(answer);
            PadScreen::Hide();
        }
        give(false);
    }

private:
    std::mutex mutex;
    std::function<void(bool)> answer;  // set while the screen is open
    bool serving = false;
    std::size_t needed = 0;
    std::optional<Clock::time_point> enough_since;
    bool cross_held = true, circle_held = true;
    int cancels = 0;                   // in a row, each asked again within kAtOnce
    Clock::time_point last_cancel{};
};
inline PadAsk pad_ask;

class PadControllerApplet final : public Core::Frontend::ControllerApplet {
public:
    PadControllerApplet(Core::HID::HIDCore& hid_core_, const Pad& pad_) : hid_core{hid_core_}, pad{pad_} {}

    void Close() const override { pad_ask.Cancel(); }

    void ReconfigureControllers(ReconfigureCallback callback,
                                const Core::Frontend::ControllerParameters& parameters) const override {
        const std::size_t needed = std::max<int>(parameters.min_players, 1), pads = Pads();
        if (!parameters.enable_single_mode && needed > pads &&
            pad_ask.Open(needed, pads, [this, callback, parameters](bool yes) {
                if (yes) {
                    Connect(callback, parameters);
                } else {
                    // The controllers stay as they were before the game asked.
                    Report("controllers", (Asked(parameters, Pads()) + ": none connected, answered cancelled").c_str());
                    callback(false);
                }
            })) {
            Report("controllers", (Asked(parameters, pads) + ": the player is asked for more").c_str());
            return;
        }
        Connect(callback, parameters);
    }

private:
    std::size_t Pads() const { return std::popcount(pad.ConnectedPlayers() | 1u); }

    // What the game asked for goes to the log: a game stuck on this screen can then be told
    // apart from one that asks for a controller this port does not provide.
    static std::string Asked(const Core::Frontend::ControllerParameters& parameters, std::size_t pads) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "Game asks for %d to %d players (single mode %d); takes pro=%d pair=%d left=%d right=%d "
                      "handheld=%d; %s, %zu PS5 controller(s)",
                      parameters.min_players, parameters.max_players, parameters.enable_single_mode,
                      parameters.allow_pro_controller, parameters.allow_dual_joycons, parameters.allow_left_joycon,
                      parameters.allow_right_joycon, parameters.allow_handheld,
                      ::Settings::IsDockedMode() ? "docked" : "handheld", pads);
        return line;
    }

    void Connect(const ReconfigureCallback& callback, const Core::Frontend::ControllerParameters& parameters) const {
        const std::size_t min_players =
            parameters.enable_single_mode ? 1 : std::max<std::size_t>(std::max<int>(parameters.min_players, 1), 1);
        const std::size_t max_players =
            parameters.enable_single_mode ? 1 : std::max<std::size_t>(std::max<int>(parameters.max_players, 1), min_players);
        const std::size_t pads = Pads();
        const std::size_t players = std::clamp(pads, min_players, max_players);
        std::size_t connected = 0;
        const int chosen = session_controller.load();
        if (hid_core.FollowsStyles()) {
            // Who already has the right controller keeps it, without a reconnect the game would see.
            auto styles = StylesOf(parameters);
            if (styles.raw == Core::HID::NpadStyleSet::None) styles.fullkey.Assign(1);
            connected = hid_core.GivePlayers(styles, players, parameters.permit_dual_joycons);
            FollowHandheld(hid_core);
        } else {
            connected = ConnectAnew(parameters, players, chosen);
        }
        Told(callback, parameters, pads, connected, chosen);
    }

    // EDEN_PAD_FOLLOW_STYLES=0: everybody is disconnected and connected again at each request.
    std::size_t ConnectAnew(const Core::Frontend::ControllerParameters& parameters, std::size_t players, int chosen) const {
        std::size_t connected = 0;
        bool handheld_given = false;
        // The handheld is a controller of its own, not player 1 with another style; player 1's
        // DualSense plays it (pad.cpp).
        auto* handheld = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld);
        handheld->Disconnect();
        for (std::size_t index = 0; index < Core::HID::HIDCore::available_controllers - 2; ++index) {
            auto* controller = hid_core.GetEmulatedControllerByIndex(index);
            controller->Disconnect();
            if (index >= players) continue;
            const auto style = ControllerStyle(parameters, index, chosen);
            if (!style) continue;
            auto* target = *style == Core::HID::NpadStyleIndex::Handheld ? handheld : controller;
            handheld_given |= target == handheld;
            // Player 1's DualSense plays the handheld from here on, and stops when a later screen
            // gives the game another controller.
            if (index == 0) handheld_in_use = target == handheld;
            target->SetNpadStyleIndex(*style);
            target->Connect(true);
            ++connected;
        }
        if (!handheld_given) handheld_in_use = false;
        return connected;
    }

    static void Told(const ReconfigureCallback& callback, const Core::Frontend::ControllerParameters& parameters,
                     std::size_t pads, std::size_t connected, int chosen) {
        const bool docked = ::Settings::IsDockedMode();
        if (const auto style = ChosenStyle(chosen); style && !TakesStyle(parameters, *style))
            Report("controllers", "This game does not take the Controller type chosen for it: it gets what it takes");
        Report("controllers", (Asked(parameters, pads) + ": connected " + std::to_string(connected) + ", answered yes").c_str());
        const bool named = parameters.allow_pro_controller || parameters.allow_dual_joycons ||
                           parameters.allow_left_joycon || parameters.allow_right_joycon;
        if (!named && parameters.allow_handheld && docked)
            Report("controllers", "This game only takes the handheld controller: it gets one in Docked mode "
                                  "too. If it refuses it, set its Console mode to Handheld in the Library");
        else if (!named && !parameters.allow_handheld)
            Report("controllers", "This game names no controller that Tengu provides: it gets a Pro Controller");
        callback(true);
    }

    Core::HID::HIDCore& hid_core;
    const Pad& pad;
};
}
