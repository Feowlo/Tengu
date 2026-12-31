// EglantinePS5 - The launcher's spacing system: one grid for every screen.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// In the 1920x1080 virtual pixels the screens are laid out in, on an 8 px grid. The PC preview's
// layout check (host/layout_check.hpp) holds the screens to the same numbers: rows with text at
// least kRowHeight high with kRowPad inside, kLabelGap between a row's label and its value,
// kPad inside panels and kGutter between them.

#pragma once

#include "pe/gfx/draw_list.hpp"

namespace pe::ui::layout
{

constexpr float kMargin = 120.0f;   // the screen's sides to its content
constexpr float kGutter = 24.0f;    // between panels
constexpr float kPad = 32.0f;       // inside a panel, every side
constexpr float kRowPad = 24.0f;    // inside a row, left and right
constexpr float kDialogPad = 40.0f; // inside a dialog, every side
constexpr float kRowHeight = 64.0f; // the least a row with text is
constexpr float kRowGap = 16.0f;    // between rows of a list (room for the focus outline)
constexpr float kRowPitch = kRowHeight + kRowGap;
constexpr float kLabelGap = 32.0f;  // a row's label to its value
constexpr float kHeadingAbove = 32.0f;
constexpr float kHeadingBelow = 16.0f;

// Two panes under a screen's title: the list 5/12 of the content's width, the detail 7/12.
constexpr gfx::Rect kListPane{120.0f, 188.0f, 688.0f, 720.0f};
constexpr gfx::Rect kDetailPane{832.0f, 188.0f, 968.0f, 720.0f};
constexpr float kListLeft = kListPane.x + kPad;                       // 152
constexpr float kListWidth = kListPane.w - 2.0f * kPad;               // 624
constexpr float kListTop = kListPane.y + kPad;                        // 220
constexpr float kDetailLeft = kDetailPane.x + kPad;                   // 864
constexpr float kDetailRight = kDetailPane.x + kDetailPane.w - kPad;  // 1768
constexpr float kDetailWidth = kDetailRight - kDetailLeft;            // 904
constexpr float kDetailTop = kDetailPane.y + kPad;                    // 220

// A settings page (Settings, a game's settings): under the page bar, down to 24 over the hint
// bar's rule (tokens.hpp kHintRuleY).
constexpr gfx::Rect kPageArea{kMargin, 188.0f, 1920.0f - 2.0f * kMargin, 740.0f};

} // namespace pe::ui::layout
