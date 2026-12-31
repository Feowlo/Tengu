// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>

#include "common/common_types.h"

namespace AudioCore::Sink {

/**
 * Fill frames for which there is no sound: from the last one that was played down to silence within about 5 ms.
 * Silence at once is a click, and the last frame held on is an offset that clicks when the sound comes back.
 *
 * @param output - Frames to fill, interleaved.
 * @param last   - The last frame played, one sample per channel. It fades along, for the next call.
 */
inline void FadeOut(std::span<s16> output, std::span<s16> last) {
    constexpr s32 Keep = 31785; // 0.97 of 32768 with every frame; the division takes the rest to exactly 0
    const std::size_t channels = last.size();
    for (std::size_t at = 0; at + channels <= output.size(); at += channels) {
        for (std::size_t channel = 0; channel < channels; ++channel) {
            last[channel] = static_cast<s16>(last[channel] * Keep / 32768);
            output[at + channel] = last[channel];
        }
    }
}

} // namespace AudioCore::Sink
