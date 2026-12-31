// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// A game being closed, from the press (or the game's own end, or the failed start's return) until
// the launcher's first picture: the switch the closing screen reads, and the close's timer.
//
// The closing screen (hud.h Loading::Step::closing, loading_scene.glsl) is drawn on the paths the
// loading screen uses, by whoever owns the display at the time:
// - Vulkan, from the GPU threads' stop (GPU::NotifyShutdown) until the renderer's teardown waits
//   for the device: a thread of the renderer's (RendererVulkan::StartClosingScreen), which
//   keeps turning while the NVN direct replay parks and copies its pipeline cache;
// - once the renderer and its device are gone (core.cpp, after gpu_core.reset), and for an
//   OpenGL session once its window is gone: a thread of its own on EGL (graphics.cpp,
//   ClosingScreen), until the launcher opens the display;
// - the launcher, while it gets ready (eglantineps5/frontend.cpp): a picture between its steps.
// EDEN_CLOSE_SCREEN=0 (env.txt): none of them, the display stands still as before; =2: all but
// the EGL thread (ScreenMode).
//
// The timer: main.cpp Begin()s it at the press and marks its steps; the core's shutdown steps
// (diagnostics.h ReportStep) and the renderer's (the park, the device's teardown) mark theirs; the
// launcher Finish()es it at its first picture with one line in stderr.log:
//   close: 2140 ms (input 2 ms, jit list 31 ms, ..., launcher 610 ms)
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace Eden {
// graphics.cpp: the closing screen's state for the Vulkan renderer's next picture.
void PrepareClosingFrame();
// graphics.cpp: the closing screen on EGL. Start: a thread of its own opens the display and draws
// until Stop (once the game's renderer, and its window, let the display go; not while a 120 Hz
// session's output settles). DrawOnCurrent: one picture on the EGL surface current on this thread,
// with a context of its own (the launcher's, while it gets ready); ReleaseOnCurrent: that context
// goes. All do nothing without a close under way (Closing::active).
namespace ClosingScreen {
void Start();
void Stop();
bool DrawOnCurrent();
void ReleaseOnCurrent();
} // namespace ClosingScreen
namespace Closing {
using Clock = std::chrono::steady_clock;
// Set from the press until the launcher's first picture.
inline std::atomic<bool> active{false};
// EDEN_CLOSE_SCREEN: 1 (or unset) every part; 0 none; 2 all but the EGL thread between the
// renderer and the launcher (the display then stands still on the last closing picture there).
inline int ScreenMode() {
    static const int mode = [] {
        const char* value = std::getenv("EDEN_CLOSE_SCREEN");
        return value == nullptr || value[0] == '\0' ? 1 : value[0] == '0' ? 0 : value[0] == '2' ? 2 : 1;
    }();
    return mode;
}
inline bool ScreenOn() {
    return ScreenMode() != 0;
}
struct TimerState {
    std::mutex mutex;
    Clock::time_point began{}, last{};
    std::string steps;
    bool timing{};
};
inline TimerState& Timer() {
    static TimerState state;
    return state;
}
// When the close began, in steady-clock milliseconds (the closing screen's time).
inline std::atomic<long long> began_ms{0};
inline long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
inline void Begin() {
    auto& timer = Timer();
    {
        std::scoped_lock lock{timer.mutex};
        if (timer.timing) return;  // (one close at a time: a second Begin keeps the first press)
        timer.began = timer.last = Clock::now();
        timer.steps.clear();
        timer.timing = true;
    }
    began_ms.store(NowMs(), std::memory_order_relaxed);
    active.store(ScreenOn(), std::memory_order_release);
}
// The time since the last step goes to this one.
inline void Step(const char* name) {
    auto& timer = Timer();
    std::scoped_lock lock{timer.mutex};
    if (!timer.timing) return;
    const auto now = Clock::now();
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - timer.last).count();
    timer.last = now;
    if (!timer.steps.empty()) timer.steps += ", ";
    timer.steps += name;
    timer.steps += ' ';
    timer.steps += std::to_string(ms);
    timer.steps += " ms";
}
inline bool Timing() {
    auto& timer = Timer();
    std::scoped_lock lock{timer.mutex};
    return timer.timing;
}
// The last step, and the line: "close: N ms (a X ms, b Y ms, ...)"; empty when no close was timed.
inline std::string Finish(const char* last) {
    Step(last);
    auto& timer = Timer();
    std::string line;
    {
        std::scoped_lock lock{timer.mutex};
        if (!timer.timing) return line;
        timer.timing = false;
        const long long total =
            std::chrono::duration_cast<std::chrono::milliseconds>(timer.last - timer.began).count();
        line = std::to_string(total) + " ms (" + timer.steps + ")";
    }
    active.store(false, std::memory_order_release);
    return line;
}
// Called by the core once the game's renderer and its device are gone (core.cpp, after
// gpu_core.reset): main.cpp points it at ClosingScreen::Start for a Vulkan session.
inline std::atomic<void (*)()> renderer_gone{nullptr};
// Waits for the caches the stop writes in the background (the NVN direct pipeline cache:
// vk_nvn_direct_background_save.cpp); main.cpp sets it in a Vulkan build. Called before the
// process ends or hands over to a fresh one (fresh_start_run.h Leave).
inline std::atomic<void (*)()> wait_saves{nullptr};
inline void WaitSaves() {
    if (auto* const wait = wait_saves.load()) wait();
}
// No launcher follows (the app closes, or a fresh process takes over): the screen's switch off.
inline void End() {
    active.store(false, std::memory_order_release);
}
} // namespace Closing
} // namespace Eden
