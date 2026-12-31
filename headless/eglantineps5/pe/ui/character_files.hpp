// EglantinePS5 - A character's files, as the launcher asks the application for them (a part of Services).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace pe::ui
{

class CharacterFiles
{
  public:
    virtual ~CharacterFiles() = default;

    // A character's 3D figure as a file (gfx/figure_file.hpp); empty when there is none.
    virtual std::string figure_file(const std::string &character)
    {
        (void)character;
        return {};
    }
    // The same one free to carry what was won, for the achievements pages (gfx/carry_file.hpp): beside its figure.
    std::string carrying_file(const std::string &character)
    {
        const std::string figure = figure_file(character);
        return figure.empty() ? figure : figure.substr(0, figure.rfind('/') + 1) + "carry.glb";
    }
    // Where the app may keep heaps of trophies it has laid (gfx/carry_store.hpp); empty: nowhere.
    virtual std::string heaps_folder()
    {
        return {};
    }
    // Another file of its folder: "trophies" (achievement_icons.hpp TrophyIcons), "still" (its picture, when it has no figure
    // yet). Empty when it has none.
    virtual std::string character_picture(const std::string &character, const std::string &name)
    {
        (void)character, (void)name;
        return {};
    }
};

} // namespace pe::ui
