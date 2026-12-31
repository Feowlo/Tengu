// SPDX-License-Identifier: GPL-3.0-or-later
// EdenServices: the achievements, for the player chosen now.
#include "../achievements/aside.h"
#include "../achievements/places.h"
#include "../achievements/saves.h"
#include "../game_versions.h"
#include "eden_services.h"
#include "pe/core/strings.hpp"
#include "profiles.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

using pe::tr;

void EdenServices::achievements_prepare() {
    if (!Eden::FilesystemAccess()) return;
    const auto who = Eden::Profiles::Resolve(user_);
    if (!who.profiles.empty()) achievement_user_ = who.profiles[static_cast<std::size_t>(who.current)].Key();
}

namespace {
// Each save of a game as the player set its versions up (game_versions.h, ShownSaves). `states`: of all games.
std::vector<pe::ui::AchievementSave> SavesOf(std::uint64_t title, const std::vector<Eden::Achievements::SaveState>& states,
                                             const Eden::GameVersions::Title& versions, bool* kept) {
    std::vector<std::string> known;
    for (const auto& state : states)
        if (state.title == title) known.push_back(state.suffix);
    std::vector<pe::ui::AchievementSave> saves;
    *kept = false;
    for (auto& save : Eden::GameVersions::ShownSaves(versions, known, tr("No update"))) {
        *kept = *kept || std::find(known.begin(), known.end(), save.suffix) != known.end();
        saves.push_back({title, std::move(save.suffix), std::move(save.name)});
    }
    return saves;
}
} // namespace

std::vector<pe::ui::AchievementSave> EdenServices::achievement_games() {
    achievements_prepare();
    // The titles with a state file (achievements/saves.h), the last played first; none that has only saves no version uses.
    const auto states = Eden::Achievements::SaveStates(Eden::Achievements::AppPlaces().state, achievement_user_);
    const auto versions = Eden::GameVersions::Detail::Read(Eden::GameVersions::StoreFile());
    std::vector<pe::ui::AchievementSave> games;
    std::set<std::uint64_t> seen;
    for (const auto& state : states) {
        if (!seen.insert(state.title).second) continue;
        bool kept = false;
        const auto saves = SavesOf(state.title, states, Eden::GameVersions::LoadFrom(versions, state.title), &kept);
        if (kept) games.insert(games.end(), saves.begin(), saves.end());
    }
    return games;
}

pe::ui::Achievements EdenServices::achievements(std::uint64_t title_id) {
    pe::ui::Achievements shown;
    if (!Eden::FilesystemAccess() || achievement_user_.empty()) return shown;
    const std::uint64_t title = title_id & ~0xFFFull;
    const Eden::Achievements::Places places = Eden::Achievements::AppPlaces();
    bool kept = false;
    shown.saves = SavesOf(title, Eden::Achievements::SaveStates(places.state, achievement_user_), Eden::GameVersions::Load(title), &kept);
    const auto group = [](const Eden::Achievements::Group& g) {
        return pe::ui::AchievementGroup{g.count, g.earned, g.points, g.max_points};
    };
    for (std::size_t i = 0; i < shown.saves.size(); ++i) {
        auto list = Eden::Achievements::Load(places, achievement_user_, title, shown.saves[i].save);
        if (i == 0) {
            shown.name = std::move(list.name);
            shown.earned = list.earned;
            shown.points = list.points;
            shown.max_points = list.max_points;
            shown.confirmed = group(list.confirmed);
            shown.unconfirmed = group(list.unconfirmed);
            shown.after_cheats = list.after_cheats;
        }
        for (auto& item : list.items)
            shown.items.push_back({std::move(item.name), std::move(item.description), std::move(item.tier), item.points, item.hidden,
                                   item.earned, item.time, item.existing, item.confirmed, item.after_cheats, item.value,
                                   item.has_progress ? item.target : 0, item.unit_seconds, std::move(item.why_not), std::move(item.id),
                                   item.while_playing, item.aside, static_cast<int>(i)});
    }
    shown.coming = shown.items.empty() && achievement_reading_.Coming(title);
    return shown;
}

bool EdenServices::set_achievement_aside(std::uint64_t title_id, const std::string& save, const std::string& id, bool aside) {
    return Eden::FilesystemAccess() && !achievement_user_.empty() &&
           Eden::Achievements::Aside::Set(Eden::Achievements::AppPlaces().state, achievement_user_, title_id, save, id, aside);
}
