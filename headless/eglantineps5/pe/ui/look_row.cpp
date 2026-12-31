// EglantinePS5 - The themes as a row of choices: Settings > Appearance > Theme, and the setup guide's step; and Darker colors.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"

#include "pe/core/strings.hpp"

namespace pe::ui
{

// (Its key is the page's to give.)
PageRow Launcher::look_row()
{
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = tr("Theme");
    row.help = tr("The colors of the menus. Each character has a theme.");
    for (const LookChoice &each : looks())
    {
        row.choices.emplace_back(tr(each.name));
        row.details.emplace_back(tr(each.summary));
    }
    row.cards = true;
    row.preview = PreviewKind::look;
    row.chosen = look_index();
    row.value = row.choices[static_cast<std::size_t>(row.chosen)];
    row.changed = prefs_.surfaces != look_for({}, playing_character_);
    row.choose = [this](int i) {
        return edit_prefs([&](Preferences &p) { p.surfaces = looks()[static_cast<std::size_t>(i)].id; }, true);
    };
    row.reset = [this] {
        return edit_prefs([&](Preferences &p) { p.surfaces = Preferences{}.surfaces; }, true);
    };
    return row;
}

// What the game on Home's card is shown as. (Its key is the page's to give.)
PageRow Launcher::home_pictures_row()
{
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = tr("Game pictures on Home");
    row.choices = {tr("Square pictures"), tr("Wide banner")};
    row.details = {tr("Square, as the other games."), tr("Large and wide, where a game has such a picture.")};
    row.cards = true;
    row.preview = PreviewKind::home_pictures;
    row.chosen = prefs_.home_wide() ? 1 : 0;
    row.value = row.choices[static_cast<std::size_t>(row.chosen)];
    row.changed = !prefs_.home_wide();
    row.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.home_pictures = i; }, true); };
    row.reset = [this] { return edit_prefs([](Preferences &p) { p.home_pictures = -1; }, true); };
    return row;
}

// The side of the raised letters the chosen game's name has on Home. (Its key is the page's to give.)
PageRow Launcher::home_name_row()
{
    PageRow row;
    row.kind = PageRow::Kind::choice;
    row.label = tr("Game name on Home");
    row.help = tr("The color on the side of its letters.");
    row.choices = {tr("Character"), tr("Letters")};
    row.details = {tr("The character's color."), tr("The letters' own color, darker.")};
    row.cards = true;
    row.preview = PreviewKind::home_name;
    row.chosen = prefs_.home_name_side;
    row.value = row.choices[static_cast<std::size_t>(row.chosen)];
    row.changed = prefs_.home_name_side != Preferences{}.home_name_side;
    row.choose = [this](int i) { return edit_prefs([&](Preferences &p) { p.home_name_side = i; }, true); };
    row.reset = [this] { return edit_prefs([](Preferences &p) { p.home_name_side = Preferences{}.home_name_side; }, true); };
    return row;
}

void Launcher::home_rows(std::vector<PageRow> &rows, int &key)
{
    rows.push_back(home_pictures_row());
    rows.back().key = ++key;
    ++key; // (its place, there or not)
    if (look_style() == nullptr)
        return;
    rows.push_back(home_name_row());
    rows.back().key = key;
}

PageRow Launcher::darker_row()
{
    PageRow row;
    row.kind = PageRow::Kind::toggle;
    row.label = tr("Darker colors");
    row.help = tr("This light look, in dark colors.");
    row.on = prefs_.darker_colors;
    row.changed = prefs_.darker_colors != Preferences{}.darker_colors;
    row.toggle = [this](bool on) { return edit_prefs([&](Preferences &p) { p.darker_colors = on; }, true); };
    row.reset = [this] { return edit_prefs([](Preferences &p) { p.darker_colors = Preferences{}.darker_colors; }, true); };
    return row;
}

} // namespace pe::ui
