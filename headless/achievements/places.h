// SPDX-License-Identifier: GPL-3.0-or-later
// Where the achievements' files are, the same for a game session and for the launcher.
// The lists of other projects are not in the app: the launcher fetches them (list_sources.h). Ours are in it when the build was given
// them (EG_OWN_LISTS, tools/package-headless-native.sh).
#pragma once
#include "achievements.h"
#include "../storage_paths.h"

namespace Eden::Achievements {
inline Places AppPlaces() {
    const std::string state = DataDir() + "/achievements", fetched = state + "/fetched/"; // (list_sources.h)
    return {fetched + "trophynx", AppFile("achievements/eglantineps5"), state, UserDir() + "/screenshots",
            fetched + "homenx", fetched + "trophynx-drafts", AppFile("achievements/confirmed.json")};
}
} // namespace Eden::Achievements
