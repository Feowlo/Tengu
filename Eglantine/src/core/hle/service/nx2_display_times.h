// SPDX-FileCopyrightText: Copyright 2026 Tengu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace Service {

/**
 * When the console's 60 Hz display shows the frames a game hands over: at one of its refreshes, never the moment
 * the frame comes. It takes a frame at the first refresh from then on, at least as many after the frame before as the
 * present interval says, and shows it a refresh later.
 *
 * A game that plans its frames by these times (it counts the refreshes a frame took and its way to the screen)
 * waited one refresh too many for every frame while each counted as shown on arrival: 60 fps became 30, 30 became 20.
 */
class Nx2DisplayTimes {
public:
    static constexpr u64 Rate = 60;

    struct Times {
        u64 latched; ///< the display took the frame
        u64 shown;   ///< the frame is on the screen
    };

    /// The frame handed over at `now`, in ticks of a clock of `frequency` a second.
    Times Show(u64 now, u64 frequency, u32 interval) {
        if (!any || now < first) {
            *this = {};
            first = now;
        }
        // A frame an eighth of a refresh late still makes its own (the presents' jitter).
        const u64 since = now - first;
        const u64 late = frequency / Rate / 8;
        u64 refresh = since <= late ? 0 : ((since - late) * Rate + frequency - 1) / frequency;
        if (any) {
            // A game that hands over more frames than the display shows never gets ahead of it by more than one.
            refresh = (std::max)(refresh, (std::min)(last + std::clamp<u32>(interval, 1, 4), refresh + 1));
        }
        last = refresh;
        any = true;
        return {first + refresh * frequency / Rate, first + (refresh + 1) * frequency / Rate};
    }

private:
    u64 first{};
    u64 last{};
    bool any{};
};

} // namespace Service
