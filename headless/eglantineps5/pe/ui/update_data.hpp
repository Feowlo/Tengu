// EglantinePS5 - Launcher: what the services say about updates of the app (services.hpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

namespace pe::ui
{

// A newer release of the app, on GitHub.
struct UpdateOffer
{
    std::string version;      // its name: "v1.000.060"
    std::uint64_t size = 0;   // its download in bytes; 0 when not known
    bool installable = false; // the app can install it itself (otherwise it is only announced)
    std::string notes;        // what the developer wrote on the release (plain text); may be empty
    bool notes_truncated = false; // the notes were cut; the rest is on the release's page
    bool asked = false; // the player asked (checked, or chose a channel): offered now
};
// What the last check for updates found (Settings > Updates).
struct UpdateCheck
{
    enum class State : std::uint8_t
    {
        never,      // not checked yet
        checking,
        up_to_date,
        ahead,      // the channel's newest is older than the app
        available,
        no_release, // the channel has none yet
        unusable,   // a newer release the app can't install
        failed,     // no answer
    };
    State state = State::never;
    std::string version; // available and ahead: the release's number
    std::string when;    // when GitHub last answered ("2026-12-26 18:05"); empty: never
    bool stable_available = false; // there has been a stable release: Stable can be chosen
};
// Where installing it is.
enum class UpdatePhase : std::uint8_t
{
    idle,
    starting,
    downloading,
    unpacking,
    ready,
    applying,
    cancelled,
    failed,
};
struct UpdateStatus
{
    UpdatePhase phase = UpdatePhase::idle;
    std::uint64_t done = 0;
    std::uint64_t total = 0; // 0 while not known
    std::string error;       // why it failed (English, technical)
};

} // namespace pe::ui
