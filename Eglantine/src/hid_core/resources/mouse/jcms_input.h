// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>

#include "common/common_types.h"

namespace Service::HID {

struct JcmsInputSensor {
    std::atomic<s32> x{};
    std::atomic<s32> y{};
    std::atomic<bool> on_surface{};
};

/// EglantinePS5: what moves the Joy-Con 2 mouse sensors that jcms.h reports to a program. Written by whoever has a
/// movement to give (a DualSense's touchpad, headless/joycon_mouse.h; the tests' file input,
/// headless/development_input.h), read by Jcms::OnUpdate, on
/// different threads. x and y are totals since the start, so a reader that comes less often loses nothing.
struct JcmsInput {
    static constexpr std::size_t Pads = 8;
    static inline std::array<JcmsInputSensor, Pads * 2> sensors{}; // controller * 2 + hand (0 left, 1 right)

    /// A program has opened the sensors and started one.
    static inline std::atomic<bool> in_use{};
    /// What the program says it plays (a party game's play reports, prepo.cpp).
    enum Sport : int { UnknownSport, MouseSport, OtherSport };
    static inline std::atomic<int> sport{UnknownSport};

    /// hands: bit 0 left, bit 1 right
    static void Move(std::size_t pad, u32 hands, bool on_surface, s32 x, s32 y) {
        for (std::size_t hand = 0; hand < 2 && pad < Pads; ++hand) {
            if ((hands >> hand & 1U) == 0) {
                continue;
            }
            auto& sensor = sensors[pad * 2 + hand];
            sensor.x.fetch_add(x, std::memory_order_relaxed);
            sensor.y.fetch_add(y, std::memory_order_relaxed);
            sensor.on_surface.store(on_surface, std::memory_order_relaxed);
        }
    }
};

} // namespace Service::HID
