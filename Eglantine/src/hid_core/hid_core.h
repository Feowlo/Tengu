// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>

#include "common/common_funcs.h"
#include "hid_core/hid_types.h"
#include "hid_core/npad_style_choice.h"

namespace Kernel {
class KernelCore;
}

namespace Core::HID {
class EmulatedConsole;
class EmulatedController;
class EmulatedDevices;
} // namespace Core::HID

namespace Core::HID {

class HIDCore {
public:
    explicit HIDCore(Kernel::KernelCore& kernel);
    ~HIDCore();

    LICHII_NON_COPYABLE(HIDCore);
    LICHII_NON_MOVEABLE(HIDCore);

    EmulatedController* GetEmulatedController(NpadIdType npad_id_type);
    const EmulatedController* GetEmulatedController(NpadIdType npad_id_type) const;

    EmulatedController* GetEmulatedControllerByIndex(std::size_t index);
    const EmulatedController* GetEmulatedControllerByIndex(std::size_t index) const;

    EmulatedConsole* GetEmulatedConsole();
    const EmulatedConsole* GetEmulatedConsole() const;

    EmulatedDevices* GetEmulatedDevices();
    const EmulatedDevices* GetEmulatedDevices() const;

    void SetSupportedStyleTag(NpadStyleTag style_tag);
    NpadStyleTag GetSupportedStyleTag() const;

    // (EglantinePS5) Every player has one physical controller that can be any of the types, so each player's type
    // follows what the game takes (npad_style_choice.h): when the game changes its styles, asks a single Joy-Con of a
    // player, or opens its controller screen. A controller that is already the right one is left alone, a player whom
    // the game takes nothing of waits and comes back with the next styles, and the player's own type returns as soon as
    // the game takes it. Off unless the frontend turns it on (Eden's own fallbacks then).

    /// `own`: the player's own type, None without one. Called when a session starts.
    void FollowStyles(bool on, NpadStyleIndex own = NpadStyleIndex::None);
    bool FollowsStyles() const { return follows_styles; }

    /// The game's controller screen: players 1 to `players` get a controller for `styles`, the others none.
    /// `permit_pair`: false when the game wants no pairs although its styles have them. Returns how many have one.
    std::size_t GivePlayers(NpadStyleTag styles, std::size_t players, bool permit_pair = true);

    /// A player's physical controller came or went.
    void SetPlayerPresent(std::size_t index, bool present);

    /// The game wants a pair (None) or a single Joy-Con of this player.
    void AskJoyAssignment(NpadIdType npad_id, JoyAssignment asked);

    /// The game disconnected this player itself: later styles do not bring them back.
    void ForgetWaiting(NpadIdType npad_id);

    /// Counts the connected players from P1-P8
    s8 GetPlayerCount() const;

    /// Returns the first connected npad id
    NpadIdType GetFirstNpadId() const;

    /// Returns the first disconnected npad id
    NpadIdType GetFirstDisconnectedNpadId() const;

    /// Sets the npad id of the last active controller
    void SetLastActiveController(NpadIdType npad_id);

    /// Returns the npad id of the last controller that pushed a button
    NpadIdType GetLastActiveController() const;

    /// Sets all emulated controllers into configuring mode.
    void EnableAllControllerConfiguration();

    /// Sets all emulated controllers into normal mode.
    void DisableAllControllerConfiguration();

    /// Reloads all input devices from settings
    void ReloadInputDevices();

    /// Removes all callbacks from input common
    void UnloadInputDevices();

    /// Number of emulated controllers
    static constexpr std::size_t available_controllers{10};

    std::unique_ptr<EmulatedController> player_1;
    std::unique_ptr<EmulatedController> player_2;
    std::unique_ptr<EmulatedController> player_3;
    std::unique_ptr<EmulatedController> player_4;
    std::unique_ptr<EmulatedController> player_5;
    std::unique_ptr<EmulatedController> player_6;
    std::unique_ptr<EmulatedController> player_7;
    std::unique_ptr<EmulatedController> player_8;
    std::unique_ptr<EmulatedController> other;
    std::unique_ptr<EmulatedController> handheld;
    std::unique_ptr<EmulatedConsole> console;
    std::unique_ptr<EmulatedDevices> devices;
    Kernel::KernelCore& kernel;
    NpadStyleTag supported_style_tag{NpadStyleSet::All};
    NpadIdType last_active_controller{NpadIdType::Handheld};

private:
    static constexpr std::size_t max_players = available_controllers - 2;
    bool IsPlaying(std::size_t index) const;
    bool GiveStyle(std::size_t index, NpadStyleTag styles);
    void TakeAway(std::size_t index);

    std::mutex follow_mutex;
    std::atomic<bool> follows_styles{};
    NpadStyleIndex own_style{NpadStyleIndex::None};
    bool pairs_refused{};                              // by the last controller screen, until the styles change
    std::array<JoyAssignment, max_players> assignments{};
    std::array<bool, max_players> waiting{};           // a player the game takes nothing of at present
};

} // namespace Core::HID
