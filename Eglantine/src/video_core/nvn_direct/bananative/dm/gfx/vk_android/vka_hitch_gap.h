// SPDX-License-Identifier: GPL-3.0-or-later
// The hitch lines' "the game meanwhile" (vka_perf.c vka_hitch_present): which guest threads ran, what the presenting one
// waited for, and the service calls that took the most time in the frame (core/hle/kernel/gap_notes.h says why).
// DM_VK_HITCH_GAP (live, default 1; 0: none).
#pragma once
#include "vka.h"

void eden_guest_gap_look(void) __attribute__((weak));
void eden_guest_gap_take(char* out, size_t size) __attribute__((weak));   // out NULL: only starts the frame's counts over

// vk-stallwd, every 10 ms: `last`: when the last present came. Looks once a frame is 40 ms late.
static inline void vka_hitch_gap_look(uint64_t now, uint64_t last) {
    if (eden_guest_gap_look && last && now > last + 40000000ull && VKA_ENV("DM_VK_HITCH_GAP", 1) > 0) eden_guest_gap_look();
}

// At each present, by the presenting thread: the frame's text when it gets a hitch line, else ""; the counts start over
static inline const char* vka_hitch_gap_take(int hitch) {
    static char text[1100];
    text[0] = 0;
    if (!eden_guest_gap_take) return text;
    if (hitch && VKA_ENV("DM_VK_HITCH_GAP", 1) > 0) eden_guest_gap_take(text, sizeof text);
    else eden_guest_gap_take(NULL, 0);
    return text;
}
