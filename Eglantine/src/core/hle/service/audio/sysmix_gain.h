// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace Service::Audio {

/// The gain of a sysmix stream, which a program may let run to a new value over a time (a fade).
class SysmixGain {
public:
    void Set(f32 target_, s64 ramp_ns) {
        constexpr s64 FramesPerSecond = 48000;
        constexpr s64 Second = 1'000'000'000;
        constexpr s64 Longest = 3600 * Second;
        target = target_;
        frames_left = std::clamp<s64>(ramp_ns, 0, Longest) * FramesPerSecond / Second;
        if (frames_left == 0) {
            gain = target;
        }
    }

    /// The gain for the next frame.
    f32 Next() {
        if (frames_left > 0) {
            gain += (target - gain) / static_cast<f32>(frames_left);
            if (--frames_left == 0) {
                gain = target;
            }
        }
        return gain;
    }

    f32 Target() const {
        return target;
    }

private:
    f32 gain{1.0f};
    f32 target{1.0f};
    s64 frames_left{};
};

} // namespace Service::Audio
