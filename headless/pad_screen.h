// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The screen a game's request for more controllers than there are puts over the game (the asking
// and answering: controller_applet.h, PadAsk; drawn as a notice of the loading screen's kind:
// loading_scene.glsl, state[5] 3). Only what the drawing side and the core read: the core asks
// Repaint once per vsync, because a game that waits for its answer often shows no new picture.
#include <atomic>
#include <chrono>
#include <cstdint>

namespace Eden::PadScreen {
// needed: the controllers the game asks for at least; connected: those there are now.
inline std::atomic<bool> open{false};
inline std::atomic<uint32_t> needed{0}, connected{0};
inline std::atomic<int64_t> opened_ms{0}, repaint_until_ms{0};
// Whether the session's renderer can draw it (the Vulkan one; graphics.cpp).
inline std::atomic<bool> drawable{false};
// The window that asks who is playing is open (player_window.h). It is a picture of its own (player_screen.h).
inline std::atomic<bool> player_open{false};
// The game is held while its programs are made (prepare_screen.h): a picture of player_screen.h too.
inline std::atomic<bool> prepare_open{false};

inline int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline void Show(uint32_t need, uint32_t have) {
    needed.store(need, std::memory_order_relaxed);
    connected.store(have, std::memory_order_relaxed);
    opened_ms.store(NowMs(), std::memory_order_relaxed);
    open.store(true, std::memory_order_release);
}
// Repainted a little longer, so a screen leaves the picture of a game that stands still.
inline void Linger() { repaint_until_ms.store(NowMs() + 700, std::memory_order_relaxed); }
inline void Hide() {
    if (open.load(std::memory_order_relaxed)) Linger();
    open.store(false, std::memory_order_release);
}
// Whether the game's last picture is to be drawn again when the game shows no new one.
inline bool Repaint() {
    if (open.load(std::memory_order_acquire) || player_open.load(std::memory_order_acquire) ||
        prepare_open.load(std::memory_order_acquire))
        return true;
    const int64_t until = repaint_until_ms.load(std::memory_order_relaxed);
    return until != 0 && NowMs() < until;
}
} // namespace Eden::PadScreen
