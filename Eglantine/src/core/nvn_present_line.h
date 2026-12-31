// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: when each present came, for uneven frames an average does not show.

#pragma once

#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/host_clock.h"
#include "common/logging.h"

namespace Core {
/// The steps of a present and of the game between two (EDEN_NVN_PRESENT_LINE): where a late one spent its time
struct PresentSteps {
    enum Step { Start, Taken, Shown, Asked, Finished, Paced, Count };
    Common::HostClock::time_point at[Count]{};
    Common::HostClock::time_point Now(Step step) {
        return at[step] = Common::HostClock::now();
    }
};
/// One line for each present that came over 21 ms after the one before (the first 400): that one's steps, the game after it, its own
inline void PresentLate(u64 own, const PresentSteps& steps) {
    static const bool on = std::getenv("EDEN_NVN_PRESENT_LINE") != nullptr;
    static PresentSteps last{};
    static int lines;
    const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
    const auto text = [&](const PresentSteps& s) {
        std::string out;
        for (int i = 1; i < PresentSteps::Count; i++) {
            out += fmt::format("{:.2f} ", ms(s.at[i - 1], s.at[i]));
        }
        return out;
    };
    if (on && own > 600 && last.at[0] != Common::HostClock::time_point{} && ms(last.at[0], steps.at[0]) > 21.0 && lines++ < 400) {
        LOG_INFO(Service, "NVN direct present {} came {:.2f} ms after the one before (take, composite wait, ask, finish, pace): that one {}| the game {:.2f} | this one {}",
                 own, ms(last.at[0], steps.at[0]), text(last), ms(last.at[PresentSteps::Paced], steps.at[0]), text(steps));
    }
    last = steps;
}
/// EDEN_NVN_PRESENT_LINE=<s>: every s seconds 90 presents in a row, each as the time since the one before + its wait for the
/// display + for the timer, in 0.1 ms.
inline void PresentLine(u64 own, Common::HostClock::time_point at, std::chrono::nanoseconds composite, std::chrono::nanoseconds paced) {
    static const int every = [] {
        const char* value = std::getenv("EDEN_NVN_PRESENT_LINE");
        return value != nullptr ? std::atoi(value) : 0;
    }();
    static Common::HostClock::time_point last{};
    static std::string line;
    static int count;
    const auto gap = at - std::exchange(last, at);
    if (every <= 0 || own % (static_cast<u64>(every) * 60) >= 90) {
        return;
    }
    const auto tenths = [](auto time) { return std::chrono::duration_cast<std::chrono::microseconds>(time).count() / 100; };
    line += fmt::format("{}+{}+{} ", tenths(gap), tenths(composite), tenths(paced));
    if (++count == 45) {
        LOG_INFO(Service, "NVN direct presents to {}: {}", own, line);
        line.clear();
        count = 0;
    }
}
} // namespace Core
