// EglantinePS5 - Which setup guide steps a player has not seen: a new step, or a step shown before
// that has since gained a choice (a background, a track, a sound set). The steps shown are
// Preferences::introduced, the choices shown with them Preferences::shown_choices.
// Checked on the PC (headless/setup_choices_check.cpp).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace pe::ui
{

using SetupChoices = std::map<std::string, std::vector<std::string>>; // step id -> choice ids

// The choices of the version that began remembering them: a player who has seen a step and has no
// list for it saw these. Frozen: a choice added later does NOT go here (or nobody hears of it).
inline const SetupChoices &first_setup_choices()
{
    static const SetupChoices first{
        {"app-background", {"tree-house", "village-in-the-air", "low-tide-island", "fantasy-landscape"}},
        {"home-music", {"happy-dance", "rhythm-garden", "hi-tech-smile", "ps5", "ps5-setup", "file"}},
        {"menu-music", {"cylinders", "up-in-the-sky", "hi-tech-settings", "ps5"}},
        {"video-preset", {"low", "balanced", "high", "ultra"}},
        {"interface-sounds", {"soft", "classic", "retro"}},
        {"focus-motion", {"glide", "lift", "pulse", "fluent", "emphasized", "snap"}},
        {"focus-glint", {"ring-light", "ring", "off"}},
        {"games-row", {"top", "bottom"}},
    };
    return first;
}

inline bool setup_has(const std::vector<std::string> &ids, const std::string &id)
{
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

// What of a step's choices the player has been shown.
inline std::vector<std::string> seen_setup_choices(const std::string &step, const std::vector<std::string> &introduced,
                                                   const SetupChoices &shown)
{
    if (const auto found = shown.find(step); found != shown.end())
        return found->second;
    if (!setup_has(introduced, step))
        return {};
    const auto found = first_setup_choices().find(step);
    return found != first_setup_choices().end() ? found->second : std::vector<std::string>{};
}

// The choices (`now`: the step's ids in this build) added since the player saw the step; none for a
// step never seen, where nothing is "new" beside the rest.
inline std::vector<std::string> new_setup_choices(const std::string &step, const std::vector<std::string> &now,
                                                  const std::vector<std::string> &introduced,
                                                  const SetupChoices &shown)
{
    std::vector<std::string> out;
    if (!setup_has(introduced, step))
        return out;
    const std::vector<std::string> seen = seen_setup_choices(step, introduced, shown);
    if (seen.empty()) // (a step that had no choices before)
        return out;
    for (const std::string &id : now)
        if (!setup_has(seen, id))
            out.push_back(id);
    return out;
}

// Whether "New options" shows the step.
inline bool setup_step_unseen(const std::string &step, const std::vector<std::string> &now,
                              const std::vector<std::string> &introduced, const SetupChoices &shown)
{
    return !setup_has(introduced, step) || !new_setup_choices(step, now, introduced, shown).empty();
}

// The step has been shown with these choices. True when that changed what is remembered.
inline bool remember_setup_step(const std::string &step, const std::vector<std::string> &now,
                                std::vector<std::string> &introduced, SetupChoices &shown)
{
    bool changed = false;
    if (!now.empty())
    {
        std::vector<std::string> seen = seen_setup_choices(step, introduced, shown);
        for (const std::string &id : now)
            if (!setup_has(seen, id))
                seen.push_back(id);
        const auto found = shown.find(step);
        if (found == shown.end() || found->second != seen)
        {
            shown[step] = std::move(seen);
            changed = true;
        }
    }
    if (!setup_has(introduced, step))
    {
        introduced.push_back(step);
        changed = true;
    }
    return changed;
}

} // namespace pe::ui
