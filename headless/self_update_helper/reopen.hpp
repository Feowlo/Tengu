// SPDX-License-Identifier: GPL-3.0-or-later
// After an update the app opens again by itself. Once, and only when nothing else runs: a game or another app that was
// started meanwhile is left alone. Ends as soon as the app is there, and after 30 seconds whatever happens.
#pragma once
#include <functional>
#include <string>

namespace self_update
{
struct Launcher
{
    std::function<std::string()> running;                      // the title in front; empty: none
    std::function<bool(const std::string &title)> launch;      // false: the console refused
    std::function<void(unsigned milliseconds)> sleep;
};
enum class Reopened
{
    yes,       // it runs
    other_app, // something else was started
    refused,   // the console did not take it
    timeout,   // taken, but it did not come up in time
};

inline Reopened reopen(const Launcher &console, const std::string &title, unsigned limit_ms = 30000, unsigned settle_ms = 2000)
{
    constexpr unsigned kStep = 250;
    unsigned waited = 0;
    bool asked = false;
    for (;; waited += kStep)
    {
        const std::string now = console.running();
        if (now == title)
            return Reopened::yes; // (or the player was faster)
        if (!now.empty())
            return Reopened::other_app;
        if (!asked && waited >= settle_ms)
        {
            asked = true;
            if (!console.launch(title))
                return Reopened::refused;
        }
        if (waited >= limit_ms)
            return Reopened::timeout;
        console.sleep(kStep);
    }
}
} // namespace self_update
