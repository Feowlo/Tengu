// SPDX-License-Identifier: GPL-3.0-or-later
// Updates: once per launch the app asks GitHub for the newest release of its repository
// (update_check/update_check.h names it), and can replace itself with it when the player says so.
//
// Both are the PS5 Native App Boilerplate's self-update kit (headless/update_check, see its
// README.md): the check compares the release's tag with this build's content version
// (sce_sys/param.json). The update downloads the release's ZIP over HTTPS, checks it against the
// SHA-256 GitHub lists for it, and streams it to the self-update helper (self-updater.elf in the
// app's folder), which the app sends to the console's payload loader: the helper checks and
// unpacks the release beside the app, and once the app has closed it replaces the app's files and
// posts a notification. Nothing is changed before the player confirms, and a failure or a cancel
// leaves the app as it was.
#pragma once
#include <cstdint>
#include <string>

namespace Eden::UpdateNotice {
// The launcher opened. opening: the app just did (else it is back from a game, and GitHub is
// asked only when the last answer is old). channel: UPDATE_CHANNEL_* (update_check.h). The check
// runs on a thread of its own, and so do the two below.
void Start(int channel, bool opening);
// The player asks now.
void CheckNow(int channel);
// The player chose another channel: what was found before is forgotten.
void ChannelChanged(int channel);

// In the order of pe::ui::UpdateCheck::State (eden_services.cpp converts by number).
enum class State { never, checking, up_to_date, ahead, available, no_release, unusable, failed };
struct Status {
    State state = State::never;
    std::string version;         // available and ahead: the release's number
    std::uint64_t checked = 0;   // when GitHub last answered (unix seconds), 0 never
};
Status LastCheck();
// Whether the repository has had a stable release (kept across launches): until then Stable
// cannot be chosen.
bool StableAvailable();
// True once, when the first stable release has just been found and Stable was not chosen.
bool TakeStableNote();

struct Offer {
    bool installable = false;  // the release can be installed by the app itself
    std::string version;       // the release's name ("v1.000.060")
    std::string available;     // its content version ("01.000.060")
    std::uint64_t size = 0;    // the ZIP's size in bytes; 0 when not known
    std::string notes;         // the release notes, plain text; empty when there are none
    bool notes_truncated = false;
    bool asked = false;        // found by a check the player asked for
};
// A newer release than this one, once, when the check's answer has come: false when there is
// nothing (yet) to tell.
bool Take(Offer* offer);

// In the order of pe::ui::UpdatePhase (eden_services.cpp converts one to the other by number).
enum class Phase { idle, starting, downloading, unpacking, ready, applying, cancelled, failed };
struct Progress {
    Phase phase = Phase::idle;
    std::uint64_t done = 0;
    std::uint64_t total = 0;      // 0 while it isn't known
    std::string time_left;        // "about 20 s left"; empty until it can be said
    std::string error;            // why it failed
};
// The update of the offered release: begins the download and the staging (true: begun), where
// it is now, stop it (nothing changed until Apply), and the go-ahead once staged (true: the
// helper waits for the app to close; close it now).
bool Begin();
Progress Poll();
void Cancel();
bool Apply();
// After a cancel or a failure, before beginning again.
void Finish();
} // namespace Eden::UpdateNotice
