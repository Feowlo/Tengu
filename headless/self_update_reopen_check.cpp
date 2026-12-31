// SPDX-License-Identifier: GPL-3.0-or-later
// The app opened again after an update (self_update_helper/reopen.hpp), with a made-up console.
#include <cstdio>
#include "self_update_helper/reopen.hpp"
using namespace self_update;
static int failed;
static void Is(const char* what, bool ok) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }
struct Fake {
    unsigned at = 0, launched_at = 0, up_after = 1500, other_at = ~0u, launches = 0;
    bool accepts = true, by_hand = false;
    Reopened Run() {
        return reopen({[&]() -> std::string {
                           if (at >= other_at) return "PPSA00001";
                           if (by_hand && at >= 1000) return "PPSA73648";
                           return launches != 0 && accepts && at - launched_at >= up_after ? "PPSA73648" : "";
                       },
                       [&](const std::string&) { return ++launches, launched_at = at, accepts; }, [&](unsigned ms) { at += ms; }}, "PPSA73648");
    }
};
int main() {
    { Fake f; Is("opened, asked once, over at once", f.Run() == Reopened::yes && f.launches == 1 && f.at <= 3750); }
    { Fake f; f.other_at = 1000; Is("a game was started before: nothing is opened", f.Run() == Reopened::other_app && f.launches == 0); }
    { Fake f; f.up_after = 20000; f.other_at = 5000; Is("a game is started while it opens: over at once", f.Run() == Reopened::other_app && f.launches == 1 && f.at <= 5250); }
    { Fake f; f.by_hand = true; Is("the player was faster", f.Run() == Reopened::yes && f.launches == 0); }
    { Fake f; f.accepts = false; Is("refused: not tried again", f.Run() == Reopened::refused && f.launches == 1); }
    { Fake f; f.up_after = 90000; Is("never comes up: 30 seconds, one try", f.Run() == Reopened::timeout && f.launches == 1 && f.at == 30000); }
    std::printf(failed ? "FAILED: %d\n" : "PASS\n", failed);
    return failed != 0;
}
