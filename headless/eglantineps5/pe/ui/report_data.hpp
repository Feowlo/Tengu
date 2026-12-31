// Tengu - Launcher: what the pages for reports on how well a game runs ask of the services (report_page.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pe/core/strings.hpp"

namespace pe::ui
{

// How a game was started the last time.
struct ReportStart
{
    bool known = false;
    std::string version;
    std::vector<std::string> mods;
    int frames = -1; // frame generation: 1 on, 0 off, -1 not known
    int target = 0;  // the rate it aimed for; 0: not known
    std::optional<std::vector<int>> settings = std::nullopt; // kSettings: those that were changed; none: not known
};
struct ReportDraft
{
    std::uint64_t title_id = 0;
    std::string version;           // empty: not known
    std::vector<std::string> mods; // those that were on
    int status = -1;               // Eden::GameReports::kStatuses
    std::vector<int> problems;     // kProblems
    std::string note;
    int after = -1;                // kAfter: when it first happened; -1: not said
    int frames = -1;               // frame generation: 1 on, 0 off, -1 not known
    int target = 0;                // the rate it aimed for, 60, 90 or 120; 0: not said
    std::optional<std::vector<int>> settings = std::nullopt; // kSettings: those that were changed; none: not said
};
// What became of the report sent last.
struct ReportSent
{
    unsigned revision = 0; // another number when something changed
    bool busy = false;
    bool taken = false;    // it is at the site
    bool gone = false;     // it was refused and is not kept
    std::string why;       // the server's word for why it is not there, or "offline", "disk"
};

// What Settings and the setup guide say of crash reports.
inline constexpr const char *kAnonymousAndFast = TR("It's anonymous and doesn't slow down your games.");
inline constexpr const char *kCrashReportHelp = TR("The game, its version, your mods and changed settings, and what went wrong. Anyone can read them.");

// Nothing here waits for the network: it is asked beside the menu.
class ReportServices
{
  public:
    virtual ~ReportServices() = default;
    virtual bool open() = 0; // the site takes reports in; else the menu shows nothing of it
    virtual std::string site() = 0; // where they can be read, without "https://"
    virtual ReportStart last_start(std::uint64_t title_id) = 0;
    virtual void send(const ReportDraft &draft) = 0;
    virtual ReportSent sent() = 0;
    // A few words, typed on the system keyboard. nullopt: cancelled.
    virtual std::optional<std::string> ask_note(const std::string &now, const std::atomic<bool> &stop) = 0;
    virtual bool in_use() = 0; // this version can send reports, whether the site is open yet or not
    virtual bool answered() = 0; // the player said whether crash reports may be sent
    // Crash reports: whether a game crashed and the player was not asked yet; their answer.
    virtual bool ask_about_crashes() = 0;
    virtual bool crash_reports() = 0;
    virtual bool set_crash_reports(bool on) = 0;
};

} // namespace pe::ui
