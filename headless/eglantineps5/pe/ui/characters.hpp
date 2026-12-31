// EglantinePS5 - The characters of the app.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/core/strings.hpp"

#include <string_view>

namespace pe::ui
{

// Each by what it wears or has, never by a name. Its trophies' icons are its trophies.png (achievement_icons.hpp), its looks
// are in look_style.cpp (LookStyle::character), its place on Home in home_layout.hpp.
struct Character
{
    const char *id;    // (Preferences::home_figure; the folder of its files, art/characters/<id>)
    const char *label; // through tr()
};
inline constexpr Character kCharacters[] = {
    {"street", TR("Streetwear")},
    {"jacket", TR("Jacket")},
    {"hoodie", TR("Hoodie")},
    {"punk", TR("Punk")},
    {"emo", TR("Emo")},
    {"coat", TR("White coat")},
    {"vesper", TR("Blades")},
};
inline const Character *character_of(std::string_view id)
{
    for (const Character &who : kCharacters)
        if (id == who.id)
            return &who;
    return nullptr;
}

} // namespace pe::ui
