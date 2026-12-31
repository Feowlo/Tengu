// Tengu - Launcher: what the pages for reports on how well a game runs keep (report_page.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/components.hpp"
#include "pe/ui/report_data.hpp"

#include <algorithm>
#include <atomic>
#include <future>
#include <optional>
#include <string>
#include <vector>

namespace pe::ui
{

struct ReportPage
{
    enum class Sheet : std::uint8_t
    {
        form,
        problems, // which: a list with ticks
        mods,     // which were on
        settings, // which were changed
        done,     // what became of it
    };
    enum class Row : std::uint8_t
    {
        status,
        problems,
        after,
        version,
        mods,
        frames,
        target,
        settings,
        note,
        send,
    };
    struct ModOn
    {
        std::string name;
        bool on = false;
    };

    Sheet sheet = Sheet::form;
    std::string game;
    std::uint64_t title_id = 0;
    int status = -1; // not said yet
    std::vector<bool> problems;
    int after = -1;  // when it first happened: a step of kAfter; -1: not said
    std::vector<std::string> versions; // that are installed; the one of the last start first
    int version = 0;
    std::vector<ModOn> mods;
    bool frames = false;  // frame generation was on
    int target = 0;       // the rate it aimed for: 0 not said, 1 to 3: 60, 90, 120
    std::vector<bool> settings; // which were changed
    bool settings_said = false; // it is known, or the player said it
    std::string note;
    ListView rows;
    int form_row = 0;     // where the form was left for a list
    bool sending = false;
    unsigned seen = 0;    // ReportSent::revision
    ReportSent result;
    std::future<std::optional<std::string>> typed;
    std::atomic<bool> typed_stop{false};

    // (Of a game that works well or never starts there is no such time.)
    bool asks_when() const
    {
        return status == 1 || status == 2 || (status != 3 && std::find(problems.begin(), problems.end(), true) != problems.end());
    }
    std::vector<Row> form() const
    {
        std::vector<Row> all{Row::status, Row::problems};
        if (asks_when())
            all.push_back(Row::after);
        all.push_back(Row::version);
        if (!mods.empty())
            all.push_back(Row::mods);
        all.push_back(Row::frames);
        if (frames)
            all.push_back(Row::target);
        all.insert(all.end(), {Row::settings, Row::note, Row::send});
        return all;
    }
};

} // namespace pe::ui
