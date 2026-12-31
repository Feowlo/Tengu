// SPDX-License-Identifier: GPL-3.0-or-later
// Checks the preparation page's course (prepare_screen.h): when the game is held and let go, and what is shown.
#include <cstdio>
#include <stdexcept>
#include <vector>

#include "prepare_screen.h"

namespace {
int failures = 0;
#define CHECK(what) \
    do { \
        if (!(what)) { \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #what); \
            ++failures; \
        } \
    } while (0)

using Screen = Eden::PrepareScreen;
struct World {
    bool due = false, showable = true, held = false, up = false, taken = true, fail = false;
    int begun = 0, ended = 0, holds = 0, why = 0, left = 120;
    unsigned done = 0, of = 1000;
    std::vector<std::pair<int, int>> pictures;
    Screen::Clock::time_point now{};
    Eden::PrepareHost Host() {
        Eden::PrepareHost host;
        host.due = [this] { return due; };
        host.begin = [this] { CHECK(held); ++begun; };
        host.look = [this](unsigned& d, unsigned& o, int& s) { d = done, o = of, s = left; return why; };
        host.end = [this](int reason) { CHECK(held); ended = reason; };
        host.hold = [this](bool on) { CHECK(on != held); held = on; ++holds; };
        host.can_show = [this] { return showable; };
        host.show = [this](int part, int seconds) {
            if (fail) throw std::runtime_error("no memory");
            up = true;
            pictures.emplace_back(part, seconds);
        };
        host.shown = [this] { return taken; };
        host.hide = [this] { up = false; };
        return host;
    }
    void Run(Screen& screen, int steps, bool circle = false, bool may = true) {
        for (int i = 0; i < steps; ++i) screen.Step(may, circle, now += std::chrono::milliseconds{4});
    }
};
} // namespace

int main() {
    { // nothing to do, or not now: the game is never held
        World w;
        Screen screen(w.Host());
        w.Run(screen, 100);
        w.due = true;
        w.Run(screen, 100, false, false);
        CHECK(!w.holds && !screen.IsOpen() && w.pictures.empty());
    }
    { // to the end; then again only when the work is due again
        World w;
        Screen screen(w.Host());
        w.due = true;
        w.Run(screen, 30);
        CHECK(screen.IsOpen() && w.held && w.up && w.begun == 1);
        CHECK(w.pictures.size() == 1 && w.pictures[0].first == 0 && w.pictures[0].second == 120);
        for (int i = 0; i < 100; ++i) {
            w.done += 10;
            w.left = 120 - i;
            w.Run(screen, 75); // 0.3 s
        }
        CHECK(w.pictures.size() > 15 && w.pictures.size() <= 31); // one a second at most
        for (std::size_t i = 1; i < w.pictures.size(); ++i) CHECK(w.pictures[i].first >= w.pictures[i - 1].first);
        CHECK(w.pictures.back().second == 30);
        w.why = Screen::kFinished;
        w.due = false;
        w.Run(screen, 70);
        CHECK(w.ended == Screen::kFinished && !w.up);
        w.due = false;
        w.Run(screen, 1000);
        CHECK(!screen.IsOpen() && !w.held && w.holds == 2 * w.begun);
        const int begun = w.begun;
        const std::size_t pictures = w.pictures.size();
        w.why = 0, w.done = 0, w.left = 90;
        w.Run(screen, 1000);
        CHECK(w.begun == begun && !w.held);
        w.due = true;
        w.Run(screen, 10);
        CHECK(screen.IsOpen() && w.held && w.up && w.begun == begun + 1);
        CHECK(w.pictures.size() == pictures + 1 && w.pictures.back() == std::make_pair(0, 120)); // from the start again
    }
    { // Circle, held down since before the page came: only its next press skips
        World w;
        Screen screen(w.Host());
        w.due = true;
        w.Run(screen, 500, true);
        CHECK(screen.IsOpen() && w.held);
        w.Run(screen, 1);
        w.Run(screen, 1, true);
        CHECK(!screen.IsOpen() && !w.held && !w.up && w.ended == Screen::kSkipped);
        w.Run(screen, 1000);
        CHECK(w.begun == 1);
    }
    { // no page can be drawn: the game goes on as ever
        World w;
        Screen screen(w.Host());
        w.due = true;
        w.showable = false;
        w.Run(screen, 1000);
        CHECK(!w.holds && !w.begun);
    }
    { // the game is left in the middle
        World w;
        {
            Screen screen(w.Host());
            w.due = true;
            w.Run(screen, 100);
            CHECK(w.held);
        }
        CHECK(!w.held && !w.up && w.ended == Screen::kLeft);
    }
    { // a picture cannot be made: the game goes on
        World w;
        Screen screen(w.Host());
        w.due = w.fail = true;
        w.Run(screen, 1);
        CHECK(!screen.IsOpen() && !w.held && w.ended == Screen::kStuck);
    }
    { // the last picture was not taken yet: none is drawn over it
        World w;
        Screen screen(w.Host());
        w.due = true;
        w.taken = false;
        w.Run(screen, 1000);
        CHECK(w.pictures.empty());
    }
    std::printf(failures ? "%d failures\n" : "the preparation page: all checks passed\n", failures);
    return failures != 0;
}
