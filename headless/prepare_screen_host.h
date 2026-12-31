// SPDX-License-Identifier: GPL-3.0-or-later
// The preparation page (prepare_screen.h) on the running session: the renderer's work, the held game, the picture.
#pragma once
#include <cstdio>
#include "core/core.h"
#include "heap_slack_trim.h"
#include "pad_screen.h"
#include "player_screen.h"
#include "prepare_screen.h"

extern "C" {
int nvn_direct_prepare_due(void) __attribute__((weak));
void nvn_direct_prepare_begin(void) __attribute__((weak));
int nvn_direct_prepare_look(unsigned* done, unsigned* total, int* seconds) __attribute__((weak));
void nvn_direct_prepare_end(int why) __attribute__((weak));
}

namespace Eden {
inline PrepareHost PrepareHostOf(Core::System& system) {
    PrepareHost host;
    if (!nvn_direct_prepare_due) return host;
    host.due = [] { return nvn_direct_prepare_due() != 0; };
    host.begin = [] { nvn_direct_prepare_begin(); };
    host.look = [](unsigned& done, unsigned& of, int& left) { return nvn_direct_prepare_look(&done, &of, &left); };
    host.end = [](int why) {
        nvn_direct_prepare_end(why);
        std::fprintf(stderr, "[Tengu] the preparation is over: the heap gave back %zu MiB\n", HeapAfterPreparation() >> 20);
    };
    host.hold = [&system](bool on) { system.HoldGame(on); };
    host.can_show = PlayerScreen::CanShow;
    host.show = [](int thousandths, int seconds) {
        PlayerScreen::ShowPreparing(thousandths, seconds);
        PadScreen::prepare_open.store(true, std::memory_order_release);
    };
    host.shown = PlayerScreen::Shown;
    host.hide = [] {
        PadScreen::Linger();
        PadScreen::prepare_open.store(false, std::memory_order_release);
        PlayerScreen::Hide();
    };
    return host;
}
} // namespace Eden
