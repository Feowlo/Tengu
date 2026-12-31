// How the launcher's motion is stepped (eglantineps5/pe/core/frame_pace.hpp), on the PC.
// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include "eglantineps5/pe/core/frame_pace.hpp"

#include <cassert>
#include <cstdio>

int main() {
    constexpr float frame = pe::FramePace::kFrame;
    const auto is = [](float value, int frames) { return std::fabs(value - frame * static_cast<float>(frames)) < 1e-5f; };
    // No frame missed, the clock wobbling by a few ms: every step the same.
    pe::FramePace steady;
    const float wobble[] = {0.0133f, 0.0201f, 0.0160f, 0.0174f, 0.0125f, 0.0207f};
    for (int i = 0; i < 600; ++i) assert(is(steady.step(wobble[i % 6]), 1));
    assert(steady.late() == 0);
    // One frame missed: a step of two, once, then on as before.
    assert(is(steady.step(2.0f * frame), 2));
    for (int i = 0; i < 100; ++i) assert(is(steady.step(frame), 1));
    assert(steady.late() == 1);
    // Every frame takes two: 30 a second at the right speed.
    pe::FramePace slow;
    float gone = 0.0f;
    for (int i = 0; i < 60; ++i) gone += slow.step(2.0f * frame);
    assert(std::fabs(gone - 2.0f) < 0.05f);
    // 59.94 Hz: no step ever doubled.
    pe::FramePace tv;
    for (int i = 0; i < 20000; ++i) assert(is(tv.step(1.0f / 59.94f), 1));
    // A long stop: no jump.
    assert(tv.step(1.5f) <= 3.0f * frame + 1e-5f);
    // 120 Hz: half steps, once it is known.
    pe::FramePace fast;
    for (int i = 0; i < 60; ++i) (void)fast.step(1.0f / 120.0f);
    assert(std::fabs(fast.step(1.0f / 120.0f) - 1.0f / 120.0f) < 1e-5f);
    // At rest, two display frames a step (menu_power.h): right on time, none late; then a press, sooner than meant.
    pe::FramePace rest;
    for (int i = 0; i < 300; ++i) assert(is(rest.step(wobble[i % 6] + frame, 2), 2));
    assert(rest.late() == 0);
    assert(is(rest.step(0.008f, 1), 1) && is(rest.step(frame, 1), 1));
    assert(is(rest.step(15.0f * frame, 15), 15));
    std::puts("frame pace: all checks passed");
    return 0;
}
