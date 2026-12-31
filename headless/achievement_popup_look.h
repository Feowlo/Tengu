// SPDX-License-Identifier: GPL-3.0-or-later
// The achievement pop-up looks as the menu does: its accent, its look, and the trophies of the character that goes with them.
#pragma once
#include <string>

#include "achievement_popup.h"
#include "eglantineps5/pe/ui/look_style.hpp"
#include "eglantineps5/pe/ui/theme.hpp"
#include "settings_store.h"
#include "storage_paths.h"

namespace Eden::Popup {

// `character`: the player's own, by id; "": not known.
inline void SetLook(Options& popup, const Preferences& wanted, const std::string& character) {
    popup.accent = wanted.accent;
    popup.surfaces = pe::ui::look_for(wanted.surfaces, character);
    popup.darker_colors = wanted.darker_colors;
    std::string who = character;
    for (const pe::ui::LookStyle& look : pe::ui::look_styles())
        if (who.empty() && popup.surfaces == look.id) who = look.character;
    popup.trophies = AppFile("characters/" + who + "/trophies.png");
}

} // namespace Eden::Popup
