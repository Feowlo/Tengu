// SPDX-License-Identifier: GPL-3.0-or-later
// A game's large programs made in one go while the game is held (DM_VK_PREPARE; when, how often and how:
// nvn_recompile_prepare.inc). The session's input thread calls Step: it asks whether the work is due, holds
// the game, shows a page with the progress and the time left, and lets the game go when all is made, when the
// player skips it (Circle) or when it does not get on. What was made is kept, the rest is made beside the game.
// Everything outside comes through Host, for the test (prepare_screen_check.cpp).
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>

namespace Eden {
struct PrepareHost {
    std::function<bool()> due;                                      // the work is there, and the game loads or is in a menu
    std::function<void()> begin;
    std::function<int(unsigned&, unsigned&, int&)> look;            // done, of, seconds left; not 0: why it is over
    std::function<void(int)> end;                                   // why
    std::function<void(bool)> hold;                                 // the game stands still, or goes on
    std::function<bool()> can_show;
    std::function<void(int, int)> show;                             // thousandths done, seconds left
    std::function<bool()> shown;                                    // the last picture was taken over
    std::function<void()> hide;
};

class PrepareScreen {
public:
    using Clock = std::chrono::steady_clock;
    enum Why : int { kFinished = 1, kStuck, kMemory, kSkipped, kLeft }; // nvn_direct_prepare_end's

    explicit PrepareScreen(PrepareHost value) : host(std::move(value)) {}
    PrepareScreen(const PrepareScreen&) = delete;
    PrepareScreen& operator=(const PrepareScreen&) = delete;
    ~PrepareScreen() { Finish(kLeft); }

    bool IsOpen() const { return open; }

    // may_start: no other page is open and the game's own picture is on the screen. circle: it is down.
    void Step(bool may_start, bool circle, Clock::time_point now = Clock::now()) {
        if (!open) {
            if (over || !may_start || now < next) return;
            next = now + std::chrono::milliseconds{16}; // (a loading's end: before its second picture)
            if (!host.due || !host.due()) return;
            if (!host.can_show()) { // nobody could tell why the game stands still
                over = true;
                return;
            }
            open = true;
            circle_up = false;
            percent = seconds = -1;
            draw_next = {};
            try {
                host.hold(true);
                host.begin();
                Look(now);
            } catch (...) {
                Finish(kStuck);
            }
            return;
        }
        // (a button counts once it was seen up: the game had it until now)
        if (!circle) circle_up = true;
        else if (circle_up) return Finish(kSkipped);
        if (now < next) return;
        try {
            Look(now);
        } catch (...) {
            Finish(kStuck);
        }
    }

private:
    void Look(Clock::time_point now) {
        next = now + std::chrono::milliseconds{250};
        unsigned done = 0, of = 0;
        int left = 0;
        if (const int why = host.look(done, of, left)) return Finish(why);
        // Once a second at most, and only what changed. Never back: more work may turn up meanwhile.
        const int at = of ? static_cast<int>(std::uint64_t{done} * 1000 / of) : 0;
        if (now < draw_next || (at / 5 == percent / 5 && Shown(left) == seconds) || !host.shown()) return;
        draw_next = now + std::chrono::seconds{1};
        percent = at > percent ? at : percent;
        seconds = Shown(left);
        host.show(percent, seconds);
    }
    // The time as the page says it: whole minutes, under one of them steps of ten seconds.
    static int Shown(int left) { return left >= 60 ? (left + 59) / 60 * 60 : (left + 9) / 10 * 10; }
    void Finish(int why) {
        if (!open) return;
        open = false;
        over = why == kSkipped || why == kLeft; // (else again after a loading, when due says so)
        host.end(why);
        host.hold(false);
        host.hide();
    }

    PrepareHost host;
    bool open = false, over = false, circle_up = false;
    int percent = -1, seconds = -1;
    Clock::time_point next{}, draw_next{};
};
} // namespace Eden
