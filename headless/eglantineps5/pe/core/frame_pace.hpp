// EglantinePS5 - How far the launcher's motion goes on from one frame to the next.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The display shows a frame every 1/60 s, whenever in that time it was made. The clock read at the start of each frame is
// early once and late the next (13 ms, then 20 ms), and motion stepped by it is uneven on the screen although no frame is
// missed: a slide looks rough. So motion goes on by whole display frames: one, or as many as really went by when a frame
// was late. Checked on the PC (headless/frame_pace_check.cpp).
#pragma once

#include <algorithm>
#include <cmath>

namespace pe
{

class FramePace
{
  public:
    static constexpr float kFrame = 1.0f / 60.0f;
    static constexpr int kMost = 3; // a long stop does not make the motion jump

    // `measured`: s from the start of the frame before to the start of this one, meant to be `apart` display frames long.
    float step(float measured, int apart = 1)
    {
        measured = std::clamp(measured, 0.0f, std::max(0.25f, kFrame * static_cast<float>(apart + 1)));
        const float meant = kFrame * static_cast<float>(apart);
        average_ += (std::min(measured / static_cast<float>(apart), 0.05f) - average_) * 0.05f;
        ++frames_;
        worst_ = std::max(worst_, measured - meant + kFrame);
        // A display that is clearly not at 60 (120 Hz): its own time.
        if (average_ < 0.0125f)
            return measured;
        // What the frames before were early or late by; what is a wobble goes, what is a lost frame adds up to one.
        owed_ = owed_ * 0.9f + measured - meant;
        const int late = std::max(0, static_cast<int>(std::floor(owed_ / kFrame + 0.35f)));
        owed_ -= static_cast<float>(late) * kFrame;
        owed_ = std::clamp(owed_, -kFrame, kFrame);
        if (late > 0)
            ++late_;
        return kFrame * static_cast<float>(std::min(apart + late, std::max(apart, kMost)));
    }
    // For the log: frames, those that came late, and the longest (s).
    long frames() const
    {
        return frames_;
    }
    long late() const
    {
        return late_;
    }
    float worst() const
    {
        return worst_;
    }

  private:
    float average_ = kFrame;
    float owed_ = 0.0f;
    long frames_ = 0, late_ = 0;
    float worst_ = 0.0f;
};

} // namespace pe
