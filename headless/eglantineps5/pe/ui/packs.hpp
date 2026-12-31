// EglantinePS5 - What the pages of the trophy packs keep (packs.cpp, packs_draw.cpp).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/ui/components.hpp"
#include "pe/ui/pack_data.hpp"
#include "pe/ui/paint_page.hpp"
#include "pe/ui/qr_code.hpp"
#include "pe/ui/tab_bar.hpp"

#include <atomic>
#include <future>
#include <optional>
#include <string>
#include <vector>

namespace pe::ui
{

// The question or the news over a page of the packs.
enum class PackAsk : std::uint8_t
{
    none,
    notice,  // before anything is asked of the marketplace: once, and when the notice changes
    report,
    remove,
    update,  // what it changes
    file,    // which of the player's files
    publish, // the statement
    code,    // the edit code, shown once
    own,     // what to do with a pack of one's own
    erase,
    address, // the page for a computer
};

struct PackPages
{
    static constexpr int kLead = 2;  // "My packs" begins with: publish a file, publish from a computer
    static constexpr int kRows = 6;

    PackState now;
    unsigned seen = ~0u;
    std::uint64_t game = 0;          // opened from this game's achievements; 0: from the page of all
    std::vector<PackShelf> tabs;
    int tab = 0;
    TabBar bar{TabSize::in_page, TabButtons::l1_r1};
    std::string words;               // searched; empty: the tab's list shows
    bool straight = false;           // the words are a code: its pack opens as soon as it is found
    ListView rows;
    page::Choice choice;
    page::Title title;

    bool open = false;               // a pack's own page
    std::string of;                  // its code
    struct Row
    {
        int game = 0, trophy = -1;   // -1: the game's name
    };
    std::vector<Row> lines;
    ListView trophies;
    page::Choice trophy_choice;

    PackAsk asking = PackAsk::none, drawn = PackAsk::none; // drawn: still shown while it closes
    int row = 0, count = 0;
    Transition rise;
    DialogPane pane;
    PackDraft draft;                 // on its way out
    std::string draft_name, draft_for; // its name now; the pack it is a new version of
    std::string own;                 // the pack of one's own that is asked about
    QrCode qr;
    std::string address;
    std::future<std::optional<std::string>> typed;
    std::atomic<bool> typed_stop{false};
    bool typing_name = false;

    PackShelf shelf() const { return tabs.empty() ? PackShelf::popular : tabs[static_cast<std::size_t>(tab)]; }
    bool searching() const { return !words.empty(); }
    int lead() const { return !searching() && shelf() == PackShelf::mine ? kLead : 0; }
    // The pack under the focus in the list; nullptr: none, or one of the first rows of "My packs".
    const Pack *chosen() const
    {
        const int at = rows.selected - lead();
        return at >= 0 && at < static_cast<int>(now.list.size()) ? &now.list[static_cast<std::size_t>(at)] : nullptr;
    }
    // Something is being sent or written: it is waited for.
    bool sending() const
    {
        return now.busy && (now.work == PackWork::take || now.work == PackWork::remove || now.work == PackWork::report || now.work == PackWork::publish ||
                            now.work == PackWork::erase);
    }
    // The pack page's pack has come, with its trophies.
    bool here() const { return open && now.pack.code == of && !lines.empty(); }
};

// What went wrong, in the player's language; what only the marketplace can know stays in its own words, in English.
std::string pack_trouble(const PackState &now);

} // namespace pe::ui
