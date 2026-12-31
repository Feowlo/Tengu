// SPDX-License-Identifier: GPL-3.0-or-later
// Builds without the PS5 OpenGL SDK have no launcher: it draws with OpenGL.
#include "frontend.h"

#include "diagnostics.h"

std::string SelectEglantinePS5Game(const std::string&) {
    Eden::Report("menu", "This build has no launcher (it needs the PS5 OpenGL SDK)");
    return {};
}
bool EglantinePS5LaunchedFromLibrary() { return false; }
void EglantinePS5OpenLibraryNext() {}
bool EglantinePS5LibraryNextPending() { return false; }
void EglantinePS5ReturnedFromGame() {}
void EglantinePS5NoStartAnimation() {}
void EglantinePS5AskVersionNext(const std::string&) {}
void EglantinePS5AskMemoryNext(const std::string&, long, long) {}
bool EglantinePS5StartedShortOfMemory() { return true; }
bool EglantinePS5RestartWanted() { return false; }
