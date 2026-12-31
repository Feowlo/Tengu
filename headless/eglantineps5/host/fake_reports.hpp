// Tengu - A made-up site for reports on how well games run, for the launcher preview on a PC: no network, no names of real games.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/report_data.hpp"

#include <optional>
#include <string>
#include <vector>

namespace pe::host
{

class FakeReports final : public ui::ReportServices
{
  public:
    // What the preview varies. there: the site takes reports in. slow: the answer comes only when slow is taken away.
    bool there = false, slow = false, crashed = false, sends = false, said = false;
    std::string trouble; // the next answer's `why`
    bool gone = false;   // ... and the report is not kept
    ui::ReportStart start{true, "1.2.0", {}};
    std::string typed = "The water in the second harbour is black.";
    std::vector<ui::ReportDraft> drafts;

    bool open() override
    {
        return there;
    }
    std::string site() override
    {
        return "reports.example.org";
    }
    ui::ReportStart last_start(std::uint64_t) override
    {
        return start;
    }
    void send(const ui::ReportDraft &draft) override
    {
        drafts.push_back(draft);
        sent_ = {sent_.revision + 1, true, false, false, {}};
    }
    ui::ReportSent sent() override
    {
        if (sent_.busy && !slow)
            sent_ = {sent_.revision + 1, false, trouble.empty(), gone, trouble};
        return sent_;
    }
    std::optional<std::string> ask_note(const std::string &, const std::atomic<bool> &) override
    {
        return typed;
    }
    bool ask_about_crashes() override
    {
        return crashed;
    }
    bool in_use() override
    {
        return true;
    }
    bool answered() override
    {
        return said;
    }
    bool crash_reports() override
    {
        return sends;
    }
    bool set_crash_reports(bool on) override
    {
        sends = on, said = true, crashed = false;
        return true;
    }

  private:
    ui::ReportSent sent_;
};

} // namespace pe::host
