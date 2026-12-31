// When the menu looks at its page, draws it and rests (eglantineps5/menu_power.h), on the PC.
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/menu_power.h"

#include <cassert>
#include <cstdio>

int main() {
    using Eden::MenuPower;
    constexpr double frame = MenuPower::kFrame;
    const pe::gfx::KeptScreen::Change same{false, 0, 0.0f}, little{true, 2, 0.01f}, much{true, 200, 0.5f};
    MenuPower power{MenuPower::Settings{}};
    double now = 1000.0;
    power.Input(now);
    // Awake: every display frame, drawn when something changed, and the display's own wait is the only one.
    assert(power.Apart(now) == 1 && power.Shows(now, little, false) && power.Next(now, now + 0.015, true) == now + 0.015);
    assert(!power.Shows(now + frame, same, false));
    assert(std::fabs(power.Next(now, now + 0.002, false) - (now + frame)) < 1e-9);
    // A second later it rests: every other frame. The next look falls inside the frame after, clear of both its ends.
    now += 1.5;
    assert(power.Apart(now) == 2);
    const double after = power.Next(now, now + 0.010, true) - (now + 0.010);
    assert(after > 0.15 * frame + frame - 1e-6 && after < 1.5 * frame);
    assert(power.Next(now, now + 0.001, true) >= now + 1.8 * frame); // (a swap that did not wait: still 30 a second)
    // What moves by itself leaves it at rest; a number that changed once too; a page that moves wakes it.
    for (int i = 0; i < 10; ++i) assert(power.Shows(now += 2 * frame, little, false) && power.Apart(now) == 2);
    (void)power.Shows(now += 2 * frame, much, false);
    assert(power.Apart(now) == 2);
    (void)power.Shows(now += 2 * frame, little, false);
    (void)power.Shows(now += 2 * frame, much, false);
    (void)power.Shows(now += 2 * frame, much, false);
    assert(power.Apart(now) == 1);
    // A press, at once; the step of time is what has passed.
    now += 10.0;
    assert(power.Expected(now, 0.033) == 2 && power.Expected(now, 0.004) == 1 && power.Expected(now, 0.5) == 2);
    power.Input(now);
    assert(power.Apart(now) == 1);
    // A picture at least once a second.
    now += 5.0;
    assert(power.Shows(now, same, false) && !power.Shows(now + 0.9, same, false) && power.Shows(now + 1.01, same, false));
    // Left alone, and behind the PS5's screens: slower, and there nothing is drawn but that one.
    now += 301.0;
    assert(power.Apart(now) == 6);
    power.Covered(true);
    assert(power.Apart(now) == 15 && power.Shows(now, much, false) && !power.Shows(now + 0.25, much, false));
    power.Covered(false);
    power.Input(now);
    assert(power.Apart(now) == 1);
    // Everything off: as it was.
    MenuPower off{MenuPower::Settings{false, false, false, 60}};
    off.Covered(true);
    assert(off.Apart(5000.0) == 1 && off.Shows(5000.0, same, false) && !off.Parts());
    std::puts("menu power: all checks passed");
    return 0;
}
