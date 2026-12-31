// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of fresh_start.h: the note one process leaves for the next (what it says comes back
// as it was written; a damaged, cut or old note is not followed; a note is followed once), and
// the choice of mode from the switch and the settings file.
#include <cassert>
#include <cstdio>
#include <string>
#include "fresh_start.h"

int main(int argc, char** argv) {
    using namespace Eden::FreshStart;
    const std::string folder = argc >= 2 ? argv[1] : ".";
    const std::string path = folder + "/fresh-start-check.txt";

    // The mode: the switch wins, then the settings file, then the default.
    assert(ModeOf(nullptr, "") == Mode::off);
    assert(ModeOf("0", "always") == Mode::off);
    assert(ModeOf("2", "off") == Mode::always);
    assert(ModeOf("1", "") == Mode::after_game);
    assert(ModeOf(nullptr, "off") == Mode::off);
    assert(ModeOf(nullptr, "always") == Mode::always);
    assert(ModeOf(nullptr, "after_game") == Mode::after_game);
    assert(ModeOf("what", "off") == Mode::off);       // an unknown switch value: the file's
    assert(ModeOf("what", "what") == Mode::off);
    assert(ModeOf("", "", Mode::off) == Mode::off);

    // A game to start again: everything comes back.
    Request game;
    game.next = Next::game;
    game.game = "/mnt/usb0/eden/roms/A game = with\\odd [0100] names.nsp";
    game.origin = 1;
    game.forwarded = true;
    game.exit_after_game = true;
    game.retries = 3;
    game.settle = true;
    game.user = 0x1a2b3c4d;
    game.at_ms = 1'800'000'000'123LL;
    const auto game_back = Parse(Compose(game));
    assert(game_back && game_back->next == Next::game && game_back->game == game.game && game_back->origin == 1 &&
           game_back->forwarded && game_back->exit_after_game && game_back->retries == 3 && game_back->settle &&
           !game_back->library && game_back->user == 0x1a2b3c4d && game_back->notice.empty() && game_back->at_ms == game.at_ms);

    // The launcher with a notice of several lines.
    Request menu;
    menu.next = Next::launcher;
    menu.library = true;
    menu.notice = "The game couldn't start because it ran out of memory.\nCode 2002-4005\\x\r\n";
    menu.at_ms = 5;
    const auto menu_back = Parse(Compose(menu));
    assert(menu_back && menu_back->next == Next::launcher && menu_back->library && menu_back->notice == menu.notice &&
           menu_back->game.empty() && menu_back->user == -1 && !menu_back->forwarded && menu_back->retries == 0);

    // Not followed: no header, cut before its end, a game without a file, values that are not what they say.
    const std::string whole = Compose(game);
    assert(!Parse(""));
    assert(!Parse("next=launcher\nend\n"));
    assert(!Parse(whole.substr(0, whole.size() - 4)));
    assert(!Parse(whole.substr(0, whole.size() / 2)));
    assert(!Parse(whole + "more\n"));
    assert(!Parse("fresh-start 1\nat=1\nnext=game\ngame=\nend\n"));
    assert(!Parse("fresh-start 1\nat=1\nend\n"));
    assert(!Parse("fresh-start 1\nat=x\nnext=launcher\nend\n"));
    assert(!Parse("fresh-start 1\nat=1\nnext=launcher\norigin=7\nend\n"));
    assert(!Parse("fresh-start 1\nat=1\nnext=launcher\nlibrary=yes\nend\n"));
    assert(!Parse("fresh-start 2\nat=1\nnext=launcher\nend\n"));
    // Followed: lines of a later version it does not know, and Windows line ends.
    assert(Parse("fresh-start 1\r\nat=1\r\nnext=launcher\r\nlater=1\r\nend\r\n"));

    // Recent: within the limit either way.
    assert(Recent(1000, 1000) && Recent(1000, 1000 + kMaxAgeMs) && !Recent(1000, 1001 + kMaxAgeMs));
    assert(Recent(kMaxAgeMs + 10, 10) && !Recent(kMaxAgeMs + 11, 10));
    assert(!Recent(0, 1000) && !Recent(1000, 0));

    // Written and taken once.
    (void)std::remove(path.c_str());
    assert(!Take(path, 1000));
    game.at_ms = 100'000;
    assert(Write(path, game));
    long long age = -1;
    const auto taken = Take(path, 103'500, &age);
    assert(taken && taken->game == game.game && age == 3500);
    assert(!Take(path, 103'500));
    // An old note is removed and not followed.
    assert(Write(path, game));
    assert(!Take(path, 100'000 + kMaxAgeMs + 1));
    assert(std::fopen(path.c_str(), "rb") == nullptr);
    // A damaged one too.
    if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
        std::fputs("fresh-start 1\nat=100000\nnext=game\n", file);
        std::fclose(file);
    }
    assert(!Take(path, 100'001));
    assert(std::fopen(path.c_str(), "rb") == nullptr);
    // A second note replaces the first.
    assert(Write(path, game));
    menu.at_ms = 200'000;
    assert(Write(path, menu));
    const auto second = Take(path, 200'001);
    assert(second && second->next == Next::launcher && second->notice == menu.notice);
    std::puts("EDEN_FRESH_START_CHECK_PASS");
    return 0;
}
