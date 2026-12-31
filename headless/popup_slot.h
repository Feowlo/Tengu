// SPDX-License-Identifier: GPL-3.0-or-later
// The pop-up's one place on the screen: who may write it, and how far it has slid in. One writer (the pop-up's
// thread) and one reader (the thread that draws the game's picture); no lock. Nothing but the standard library, for
// the host test (tools/check-achievement-screens.py).
#pragma once
#include <algorithm>
#include <atomic>

namespace Eden {

class PopupSlot {
public:
    static constexpr double kIn = 0.35, kHold = 4.3, kOut = 0.35; // about 5 s in all
    static constexpr double kGap = 0.5;                           // nothing drawn before the next one
    static constexpr double kLongestStep = 0.1; // a pause or a slow picture does not eat the pop-up's time

    // ---- the writer ----
    // Nothing is in the place: it may be written, then Publish().
    bool Free() const { return !full_.load(std::memory_order_acquire); }
    void Publish() { full_.store(true, std::memory_order_release); }
    // The session ends.
    void Withdraw() { full_.store(false, std::memory_order_release); }

    // ---- the reader, once a picture ----
    // How far the pop-up is in: 0 outside the screen .. 1 in its place; negative: nothing to draw. `blocked` (a
    // loading screen or another full screen): not drawn, and its time stands. With nothing there: one atomic load.
    float Step(double now, bool blocked) {
        if (!full_.load(std::memory_order_acquire)) {
            elapsed_ = 0;
            last_ = -1;
            return -1;
        }
        if (blocked) {
            last_ = -1;
            return -1;
        }
        if (last_ >= 0) elapsed_ += std::clamp(now - last_, 0.0, kLongestStep);
        last_ = now;
        const double shown = kIn + kHold + kOut;
        if (elapsed_ >= shown + kGap) {
            elapsed_ = 0;
            last_ = -1;
            full_.store(false, std::memory_order_release);
            return -1;
        }
        if (elapsed_ >= shown) return -1;
        const double in = std::min({elapsed_ / kIn, (shown - elapsed_) / kOut, 1.0});
        return static_cast<float>(1.0 - (1.0 - in) * (1.0 - in) * (1.0 - in));
    }

private:
    std::atomic<bool> full_{false};
    double elapsed_ = 0, last_ = -1;
};

} // namespace Eden
