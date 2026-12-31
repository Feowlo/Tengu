// Tengu - Renderer switches changed while a game runs, for tests only: a fault that takes a person to reach is looked at
// once, with one switch after the other, instead of a start for each.
//
// EDEN_LIVE_SWITCHES=1 (off by default; needs EDEN_SHOT_EVERY_S, whose thread looks at the file): <logs>/live.txt. Its first
// line is a number, each further line NAME=VALUE (nothing after the "=": as if never set). When the number changes, the
// lines are handed to the renderer, which takes them at the next frame (vka_ctl.c). Switches it reads once stay as they are.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" void dm_gfx_ctl_env(const char* key, const char* value);

namespace Eden::LiveSwitches {

inline void Look(const std::string& path) {
    static const bool on = std::getenv("EDEN_LIVE_SWITCHES") != nullptr;
    if (!on) return;
    std::FILE* const file = std::fopen(path.c_str(), "rb");
    if (!file) return;
    static std::string last;
    char text[256];
    bool first = true, changed = false;
    while (std::fgets(text, sizeof(text), file)) {
        std::string line{text};
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (first) {
            changed = !line.empty() && line != last;
            if (changed) last = line;
            first = false;
        } else if (const auto at = line.find('='); changed && at != std::string::npos && at != 0) {
            dm_gfx_ctl_env(line.substr(0, at).c_str(), line.substr(at + 1).c_str());
            std::fprintf(stderr, "EDEN_LIVE %s: %s\n", last.c_str(), line.c_str());
        }
        if (!changed) break;
    }
    std::fclose(file);
}

} // namespace Eden::LiveSwitches
