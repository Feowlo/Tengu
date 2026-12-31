// EglantinePS5 - Sizes and rates of a 3D figure, all in one place to be tuned.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

namespace pe::gfx::figure_tuning
{

// ---- the picture ----
// Drawn this many times as large as shown in each direction, then averaged: what smooths its edges.
inline constexpr int kScale = 2; // (the last shader averages 2x2)
// The figure's picture is at most this high; a larger place on screen (4K) stretches it.
inline constexpr int kMostHigh = 1080;
// Room round the figure for its line and for the small moves of standing, in metres.
inline constexpr float kRoom = 0.045f;
// The camera of the approved pictures: turned, raised (degrees), and this far away in metres.
inline constexpr float kTurn = -22.0f;
inline constexpr float kRaise = 1.5f;
inline constexpr float kAway = 5.35f;

// ---- how often it is drawn, in pictures a second ----
inline constexpr float kMoving = 30.0f;  // in a move, or fading into one
inline constexpr float kStanding = 15.0f; // breathing
// A picture is drawn in so many parts, one a frame, so that no frame of the menu comes late for it (EDEN_FIGURE_PARTS: 1 to 3).
inline constexpr int kParts = 3;

// ---- what it does ----
inline constexpr float kNodFirst = 5.0f; // seconds after it appears
inline constexpr float kNodLeast = 9.0f; // and between nods, by chance from least to most
inline constexpr float kNodMost = 20.0f;
inline constexpr int kNodTimes = 2;       // the move is played so often in a row
inline constexpr float kBlinkLeast = 2.5f; // seconds between blinks
inline constexpr float kBlinkMost = 6.5f;
inline constexpr float kHabitFirst = 20.0f; // seconds to the first time it does what is its own
inline constexpr float kHabitLeast = 40.0f; // and between the times
inline constexpr float kHabitMost = 90.0f;
// A figure whose file has moves laid on its loop ("alive"): small acts (act_*) by chance, a look to the list (glance),
// answers to the player (react_move, react_done), eye jumps and double blinks. Its whole-pose nod and habit are left out.
inline constexpr float kActFirst = 6.0f;
inline constexpr float kActLeast = 12.0f;
inline constexpr float kActMost = 25.0f;
inline constexpr float kGlanceFirst = 14.0f;
inline constexpr float kGlanceLeast = 12.0f;
inline constexpr float kGlanceMost = 18.0f;
inline constexpr float kQuietAfter = 2.0f;  // no act or glance so soon after a reaction, an act or a glance
inline constexpr float kSmallApart = 0.8f;  // between two small reactions
inline constexpr float kTapFirst = 12.9f;   // act_tap starts only so far into the loop (its weight is off that foot)
inline constexpr float kTapLast = 15.7f;
inline constexpr float kAliveBlinkLeast = 2.0f;
inline constexpr float kAliveBlinkMost = 6.2f;
inline constexpr float kBlinkDouble = 0.2f;   // one blink in five is double,
inline constexpr float kBlinkAgain = 0.34f;   // so long after the first one began
inline constexpr float kEyeLeast = 0.7f;      // seconds between the eyes' small jumps,
inline constexpr float kEyeMost = 3.2f;
inline constexpr float kEyeTakes = 0.05f;     // each so long
inline constexpr float kBlend = 0.35f;    // seconds from one move into another
inline constexpr float kAppear = 0.45f;   // seconds to fade in once it is read
inline constexpr float kKeep = 1.0f;      // out of sight so long, everything of it is given back
inline constexpr float kBefore = 3.0f;    // the last picture of the one before stays at most so long while the next is made

// ---- the look (shares of the file's own unit, as in the drawn pictures) ----
inline constexpr float kTogether = 0.0100f; // how far the light runs together before it is cut into tones
inline constexpr float kWeight = 0.84f;   // of the outlines
inline constexpr float kReach = 0.0135f;  // the widest line (times kWeight)
inline constexpr int kReachMost = 60;     // in points of the large picture: what the packing holds
inline constexpr int kShadeMost = 1024;   // the light's view of one that carries, in points a side (it takes a corner of the paint)

// ---- what a file may hold ----
inline constexpr std::size_t kFileMost = 32u << 20;
inline constexpr std::size_t kTextMost = 4u << 20;
inline constexpr std::size_t kPointsMost = 250000;
inline constexpr std::size_t kOrderMost = 1500000;
inline constexpr std::size_t kBonesMost = 256;
inline constexpr std::size_t kMovesMost = 64;
inline constexpr std::size_t kShapesMost = 64;
inline constexpr std::size_t kKeysMost = 20000;
inline constexpr int kPictureMost = 2048;

} // namespace pe::gfx::figure_tuning
