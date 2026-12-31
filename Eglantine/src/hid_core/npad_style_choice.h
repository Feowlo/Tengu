// SPDX-License-Identifier: GPL-3.0-or-later
// (EglantinePS5) Which controller a player has, for the styles a game takes. One physical controller each
// (a DualSense) stands in for any of them, so the type follows the game instead of asking the player:
// headless/controller_applet.h (the game's controller screen) and HIDCore::SetSupportedStyleTag (a game
// that changes its styles without that screen) both choose here.
#pragma once

#include <cstddef>
#include <optional>

#include "hid_core/hid_types.h"

namespace Core::HID {

/// What a game asked of one player's Joy-Cons (nn::hid::SetNpadJoyAssignmentMode...): a pair, or a single one.
enum class JoyAssignment : u8 { None, Single, SingleLeft, SingleRight };

/// The styles as this emulator can answer them: a pair also for a style without a name (UnnamedStylesAsPair).
inline NpadStyleTag AnsweredStyles(NpadStyleTag styles) {
    if (UnnamedStylesAsPair(styles) != 0) {
        styles.joycon_dual.Assign(1);
    }
    return styles;
}

inline bool TakesStyle(NpadStyleTag styles, NpadStyleIndex style) {
    switch (style) {
    case NpadStyleIndex::Fullkey:
        return styles.fullkey != 0;
    case NpadStyleIndex::Handheld:
        return styles.handheld != 0;
    case NpadStyleIndex::JoyconDual:
        return AnsweredStyles(styles).joycon_dual != 0;
    case NpadStyleIndex::JoyconLeft:
        return styles.joycon_left != 0;
    case NpadStyleIndex::JoyconRight:
        return styles.joycon_right != 0;
    default:
        return false;
    }
}

/// The player's own choice when the game takes it (None: no choice), else a Pro Controller, a Joy-Con pair, single
/// Joy-Cons (left for players 1 and 3, right for 2 and 4 when the game takes both: Captain Toad's two-player mode
/// expects them so), the handheld for player 1. Nothing when the game takes none of them.
///
/// A pair goes before a single Joy-Con also in a motion game: both its halves get the DualSense's motion (six_axis.cpp),
/// so a swing counts whichever hand the game reads, and no button is missing. Only a player of whom the game asked a
/// single Joy-Con (`asked`) gets one although it takes pairs.
inline std::optional<NpadStyleIndex> ChooseNpadStyle(NpadStyleTag styles, std::size_t index, NpadStyleIndex own,
                                                     JoyAssignment asked = JoyAssignment::None) {
    const bool left = TakesStyle(styles, NpadStyleIndex::JoyconLeft);
    const bool right = TakesStyle(styles, NpadStyleIndex::JoyconRight);
    const bool pair = TakesStyle(styles, NpadStyleIndex::JoyconDual) && (asked == JoyAssignment::None || !(left || right));
    if (own == NpadStyleIndex::JoyconDual ? pair : TakesStyle(styles, own)) {
        // (the handheld is one controller: a game played with it has one player)
        return own != NpadStyleIndex::Handheld || index == 0 ? std::optional{own} : std::nullopt;
    }
    if (TakesStyle(styles, NpadStyleIndex::Fullkey)) {
        return NpadStyleIndex::Fullkey;
    }
    if (pair) {
        return NpadStyleIndex::JoyconDual;
    }
    if (left && right) {
        const bool is_left = asked == JoyAssignment::SingleLeft || (asked != JoyAssignment::SingleRight && index % 2 == 0);
        return is_left ? NpadStyleIndex::JoyconLeft : NpadStyleIndex::JoyconRight;
    }
    if (left || right) {
        return left ? NpadStyleIndex::JoyconLeft : NpadStyleIndex::JoyconRight;
    }
    if (TakesStyle(styles, NpadStyleIndex::Handheld) && index == 0) {
        return NpadStyleIndex::Handheld;
    }
    return std::nullopt;
}

} // namespace Core::HID
