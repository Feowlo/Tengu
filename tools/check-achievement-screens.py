#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The achievements' screens and pop-up, without any drawing, on the PC.

  - pe/ui/achievement_view.hpp: the counts per group and tier, the headline, the two groups, the three orders and the
    three filters, moving past headings, the plain reasons.
    Several saves of one game: a list for each, and together each achievement once.
  - popup_slot.h: one pop-up at a time, about 5 s, its time standing under a loading screen and across a pause, and
    the place free again only after a gap.
  - hud.h, PlacePopup: the top right, under the overlay when that stands there.
  - that nothing is done while nothing is shown, and that the achievements' switch gates the engine and the pop-up.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
headless = root / 'headless'

main = (headless / 'main.cpp').read_text()
assert 'game && wanted.achievements' in main, 'the achievements switch does not gate the engine'
assert 'if (wanted.achievement_popup)' in main
assert 'Eden::Popup::Stop();' in main
# The loading screen and the controllers' screen are never covered.
graphics = (headless / 'graphics.cpp').read_text()
popup = graphics.split('PopupPicture GetVulkanPopup()', 1)[1].split('bool LoadingTick', 1)[0]
assert 'vulkan_loading' in popup and 'PadScreen::open' in popup
window = (root / 'Eglantine/src/video_core/renderer_vulkan/present/window_adapt_pass.cpp').read_text()
assert 'if ((hud.width || popup_fits) && !hud_pipeline)' in window
assert 'if (popup_fits && !popup_page && !popup_set)' in window  # no buffer before the first pop-up

# The page bar: Achievements third, Settings (and the pages under it) fourth. Square is a game's achievements in
# Home and in the Library, after Game settings in both bars; R2 is its tile.
ui = headless / 'eglantineps5/pe/ui'
launcher = (ui / 'launcher.cpp').read_text()
assert 'TR("Library"), TR("Achievements"),' in launcher and 'return 3; // Settings and the pages under it' in launcher
for page in ('library.cpp', 'home.cpp'):
    source = (ui / page).read_text()
    assert 'hints.push_back({Pad::square, TR("Achievements"), Pad::none, true});' in source, page
    assert 'case Key::r2:' in source and 'open_game_achievements(' in source, page
assert 'if (hint.after_triangle)' in (ui / 'components.cpp').read_text()

with tempfile.TemporaryDirectory() as directory:
    binary = Path(directory) / 'screens'
    source = Path(directory) / 'screens.cpp'
    source.write_text(r'''#include "pe/ui/achievement_view.hpp"
#include "hud.h"
#include "popup_slot.h"
#include <cassert>
#include <cmath>
#include <cstring>
#include <string>

struct Item {
    std::string tier = "bronze";
    bool earned = false;
    long time = 0;
    double value = 0, target = 0;
    bool confirmed = true, after_cheats = false;
    std::string unavailable;
    bool aside = false;
    std::string id;
    int save = 0;
};
using namespace pe::ui::achievement_view;

static std::string rows(const std::vector<Entry>& entries) {
    std::string out;
    for (const Entry& e : entries) {
        out += e.item < 0 ? std::string(e.heading >= kSaves ? "S" + std::to_string(e.heading - kSaves) + ":" : e.heading == 2 ? "A:" : e.heading ? "U:" : "C:") : std::to_string(e.item) + " ";
        if (e.under >= 0) out += e.under == 2 ? "A:" : e.under ? "U:" : "C:"; // (in the same row)
    }
    return out;
}

int main() {
    std::vector<Item> items(7);
    items[0] = {"platinum"};
    items[1] = {"gold", true, 100};
    items[2] = {"silver", false, 0, 20, 100};
    items[3] = {"bronze", true, 300};
    items[4] = {"bronze", false, 0, 90, 100};
    items[5] = {"bronze"};
    items[5].unavailable = "not available on this game version";
    items[6] = {"silver", true, 200};
    items[6].confirmed = false;

    const Counts counts = count(items);
    assert(counts.confirmed.total == 6 && counts.confirmed.earned == 2);
    assert(counts.unconfirmed.total == 1 && counts.unconfirmed.earned == 1);
    assert(&counts.headline() == &counts.confirmed && counts.headline_confirmed());
    assert(counts.confirmed.tier_total[0] == 3 && counts.confirmed.tier_earned[2] == 1 && counts.confirmed.tier_total[3] == 1);
    {
        std::vector<Item> only(2);
        only[0].confirmed = only[1].confirmed = false;
        only[0].earned = true;
        const Counts c = count(only);
        assert(&c.headline() == &c.unconfirmed && !c.headline_confirmed() && c.headline().earned == 1);
        only[0].after_cheats = true; // shown as earned, not counted
        assert(count(only).unconfirmed.earned == 0);
        assert(count(std::vector<Item>{}).headline_confirmed());
    }

    assert(rows(entries(items, Sort::list_order, Filter::all)) == "C:0 1 2 3 4 5 U:6 ");
    // Highest level first; equal ones as listed.
    const auto levels = entries(items, Sort::level, Filter::all);
    for (std::size_t i = 1; i < levels.size(); ++i)
        assert(levels[i].item < 0 || levels[i - 1].item < 0 ||
               tier_of(items[static_cast<std::size_t>(levels[i - 1].item)].tier) >= tier_of(items[static_cast<std::size_t>(levels[i].item)].tier));
    assert(rows(entries(items, Sort::earned_first, Filter::all)) == "C:3 1 0 2 4 5 U:6 ");
    assert(rows(entries(items, Sort::closest, Filter::all)) == "C:4 2 0 5 1 3 U:6 ");
    assert(rows(entries(items, Sort::list_order, Filter::earned)) == "C:1 3 U:6 ");
    assert(rows(entries(items, Sort::list_order, Filter::to_earn)) == "C:0 2 4 5 "); // an empty group has no heading
    assert(entries(std::vector<Item>{}, Sort::closest, Filter::all).empty());
    // One set aside: a group of its own, in "All" only, and not counted; earned after all, it is as any other.
    items[2].aside = items[6].aside = true;
    assert(rows(entries(items, Sort::list_order, Filter::all)) == "C:0 1 3 4 5 U:6 A:2 ");
    assert(rows(entries(items, Sort::list_order, Filter::to_earn)) == "C:0 4 5 ");
    assert(count(items).confirmed.total == 5 && count(items).unconfirmed.total == 1);
    items[2].aside = items[6].aside = false;

    // The earned ones on top under their own heading (-2), newest first, and folded; the others keep their groups.
    const auto top = earned_on_top(items, Sort::list_order, false), folded = earned_on_top(items, Sort::list_order, true);
    int won = 0;
    for (const auto &item : items) won += item.earned ? 1 : 0;
    assert(top.front().heading == kEarned && folded.front().heading == kEarned && folded[1].item < 0);
    assert(top.size() == folded.size() + static_cast<std::size_t>(won));
    for (int i = 1; i <= won; ++i) assert(items[static_cast<std::size_t>(top[static_cast<std::size_t>(i)].item)].earned);
    for (const auto &row : folded) assert(row.item < 0 || !items[static_cast<std::size_t>(row.item)].earned);
    assert(earned_on_top(std::vector<Item>{}, Sort::closest, true).empty());

    const auto all = entries(items, Sort::list_order, Filter::all);
    assert(step_item(all, 1, 1, false) == 2);
    assert(step_item(all, 6, 1, false) == 8); // past the second heading
    assert(step_item(all, 8, -1, false) == 6);
    assert(step_item(all, 1, -1, false) == 1 && step_item(all, 8, 1, false) == 8);
    assert(step_item(all, 8, 1, true) == 1 && step_item(all, 1, -1, true) == 8);

    // Three saves of one game: a list for each, and together each achievement once.
    {
        std::vector<Item> of(9);
        for (std::size_t i = 0; i < of.size(); ++i) of[i].id = "id" + std::to_string(i % 3), of[i].save = static_cast<int>(i / 3);
        of[0].earned = true, of[0].time = 500;                  // in the first and the second, and there earlier
        of[3].earned = true, of[3].time = 200;
        of[1].target = of[4].target = of[7].target = 10;        // in none: 2, 7 and 5 of 10
        of[1].value = 2, of[4].value = 7, of[7].value = 5;
        of[2].earned = of[2].after_cheats = true, of[2].time = 1; // with cheats in the first, without in the third
        of[8].earned = true, of[8].time = 900;
        of[5].confirmed = false;
        const auto one = together(of);
        assert(one.size() == 3 && one[0].time == 200 && one[1].value == 7 && !one[1].earned && one[2].time == 900 && !one[2].after_cheats);
        assert(count(one).confirmed.total == 3 && count(one).confirmed.earned == 2);
        assert(count(of_save(of, 0)).confirmed.earned == 1 && count(of_save(of, 1)).confirmed.earned == 1 && count(of_save(of, 2)).confirmed.earned == 1);
        assert(count(together(of_save(of, 1))).unconfirmed.total == 1);
        of[1].aside = true; // set aside in one save, still to earn in the others
        assert(!together(of)[1].aside);
        of[4].aside = of[7].aside = true;
        assert(together(of)[1].aside && count(together(of)).confirmed.total == 2);
        of[1].aside = of[4].aside = of[7].aside = false;
        const auto lists = entries(of, Sort::list_order, Filter::all, 3);
        assert(rows(lists) == "S0:C:0 1 2 S1:C:3 4 U:5 S2:C:6 7 8 ");
        assert(rows(entries(of, Sort::list_order, Filter::earned, 3)) == "S0:C:0 2 S1:C:3 S2:C:8 ");
        assert(rows(entries(of, Sort::closest, Filter::to_earn, 3)) == "S0:C:1 S1:C:4 U:5 S2:C:7 6 "); // (no name over an empty list elsewhere)
        assert(step_item(lists, 3, 1, false) == 5);                        // past a name
        assert(step_save(lists, 2, 1) == 5 && step_save(lists, 8, 1) == 10 && step_save(lists, 11, 1) == 11);
        assert(step_save(lists, 12, -1) == 5 && step_save(lists, 6, -1) == 1 && step_save(lists, 2, -1) == 2);
        assert(step_save(entries(of_save(of, 0), Sort::level, Filter::all), 1, 1) == 1); // one save: nowhere to go
        assert(together(std::vector<Item>{}).empty());
    }

    // The game's name is not put before a version's that says it.
    assert(says_the_game("KC8D v4 no mods", "Kart Carnival 8 Deluxe") && says_the_game("kart carnival 8 deluxe v3", "Kart Carnival 8 Deluxe"));
    assert(!says_the_game("v4.0.1", "Kart Carnival 8 Deluxe") && !says_the_game("KC8Deluxe", "Kart Carnival 8 Deluxe") && !says_the_game("Modded", "Mod"));
    assert(!says_the_game("", "") && !says_the_game("Z v1", "Zenith") && says_the_game("Zenith", "Zenith"));

    assert(!std::strcmp(plain_reason("not available on this game version"), "Not available on this game version"));
    assert(std::strstr(plain_reason("the save is encrypted"), "save cannot be read"));
    assert(std::strstr(plain_reason("anything else"), "cannot check"));

    // The pop-up: nothing, then one card for about 5 s, a gap, and the place free again.
    Eden::PopupSlot slot;
    assert(slot.Free() && slot.Step(0, false) < 0);
    slot.Publish();
    assert(!slot.Free()); // one at a time
    double now = 100;
    for (int i = 0; i < 600; ++i) assert(slot.Step(now += 1.0 / 60, true) < 0); // a loading screen: it waits
    assert(slot.Step(now += 1.0 / 60, false) == 0);
    double seen = 0;
    float most = 0;
    while (true) {
        const float in = slot.Step(now += 1.0 / 60, false);
        if (in < 0) break;
        assert(in <= 1.0f);
        most = std::max(most, in);
        seen += 1.0 / 60;
    }
    assert(most == 1.0f && seen > 4.9 && seen < 5.1);
    assert(!slot.Free()); // the gap
    while (!slot.Free()) assert(slot.Step(now += 1.0 / 60, false) < 0);
    // A long stop between two pictures takes only a step of it.
    slot.Publish();
    slot.Step(now, false);
    for (int i = 0; i < 60; ++i) slot.Step(now += 1.0 / 60, false);
    assert(slot.Step(now += 60.0, false) == 1.0f);
    slot.Withdraw();
    assert(slot.Free() && slot.Step(now, false) < 0);

    static const uint32_t pixel = 0;
    Eden::PopupPicture picture{&pixel, 640, 120, 1, 1.0f};
    Eden::HudPlacement none{};
    auto place = Eden::PlacePopup(picture, none, 1920, 1080);
    assert(place.x == 1920 - 640 - 44 && place.y == 44 && place.box_w == 640 && place.box_h == 120);
    Eden::HudPlacement hud{};
    hud.shown = true;
    hud.box_x = 1600, hud.box_y = 20, hud.box_w = 300, hud.box_h = 60;
    assert(Eden::PlacePopup(picture, hud, 1920, 1080).y == 20 + 60 + 22);
    picture.in = 0;
    assert(Eden::PlacePopup(picture, none, 1920, 1080).box_w == 0);
    picture.in = 1;
    assert(Eden::PlacePopup(picture, none, 320, 180).box_w == 0); // larger than the frame: nothing
    assert(Eden::PlacePopup(Eden::PopupPicture{}, none, 1920, 1080).box_w == 0);
}
''')
    subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-fsanitize=address,undefined',
                    '-I', str(headless), '-I', str(headless / 'eglantineps5'), str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('Achievement screens: counts, groups, orders, filters, one pop-up at a time, placement PASS')
