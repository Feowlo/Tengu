#pragma once

#include <string>
#include "../multiplayer.h"

std::string SelectEglantinePS5Game(Eden::Multiplayer::RoomClient& rooms, const std::string& launch_error = {});
// "Who is playing?" before the launcher or a tile's game (headless/player_start.h), in the player window
// (player_window.h). The mark starts on the profile of this PS5 user. can_leave: Circle leaves (a tile's game does not
// start). *key: the profile chosen. not_asked: it could not be shown.
enum class EglantinePS5Player { not_asked, chosen, left };
EglantinePS5Player AskEglantinePS5Player(int user, bool can_leave, std::string* key);
// Whether the game the last SelectEglantinePS5Game returned was started from the Library page
// (false: from Home, or no game).
bool EglantinePS5LaunchedFromLibrary();
// The launcher's language tag ("ja-JP"); empty when no launcher has opened in this process.
std::string EglantinePS5Language();
// The next SelectEglantinePS5Game opens on the Library, with the last game chosen in it, instead
// of Home: the way back to where a game that did not start was started (headless/boot_monitor.h).
void EglantinePS5OpenLibraryNext();
// Whether that was asked for and no launcher has opened since.
bool EglantinePS5LibraryNextPending();
// The process was started to carry on after a game (headless/fresh_start.h): its first launcher
// is the one a game returns to (the resume sound, no update question), not the app opening.
void EglantinePS5ReturnedFromGame();
// A game starts without the launcher first (a tile's, autoboot.txt): no start animation in this
// process (pe/ui/start_animation.hpp; also off after a game, after a failure and with
// EDEN_START_ANIMATION=0).
void EglantinePS5NoStartAnimation();
// The next SelectEglantinePS5Game opens with the version picker of this game (its file in the games
// folder) over Home: a PS5 home screen tile of a game with several versions (game_versions.h).
void EglantinePS5AskVersionNext(const std::string& file);
// The next one opens with "Not enough free memory" for this game's file (start_memory.h), both figures in MiB; and whether
// the game the last one returned was started by that question's "Start anyway".
void EglantinePS5AskMemoryNext(const std::string& file, long free_mib, long wanted_mib);
bool EglantinePS5StartedShortOfMemory();
// Whether the launcher ended with "Restart now" (restart.cpp): the app starts again instead of closing.
bool EglantinePS5RestartWanted();
