// EglantinePS5 - Launcher: the video presets (Settings > Video > Preset, and a game's own in its
// Game settings > Video) as a row of cards. Moving between cards only highlights; Cross chooses
// one and sets its values (headless/video_presets.h has the table, docs/VIDEO-PRESETS.md says why).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/ui/launcher.hpp"
#include "pe/ui/layout.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace pe::ui
{

using audio::Cue;

namespace
{

// What a card is, besides a preset (0 and up).
constexpr int kFollowsSettings = -2;
constexpr int kCustom = -1;

const char *anti_aliasing_name(int value)
{
    return value == 1 ? "FXAA" : value == 2 ? "SMAA" : tr("Off");
}

std::string anisotropy_name(int value)
{
    return value <= 0 ? std::string{tr("Auto")} : std::to_string(1 << std::clamp(value, 1, 4)) + "x";
}

std::string pick(const std::vector<std::string> &values, int index)
{
    return index >= 0 && index < static_cast<int>(values.size()) ? values[static_cast<std::size_t>(index)] :
                                                                   std::string{"-"};
}

// A resolution's short name is how its label starts: "1.5x (sharper)" is "1.5x".
std::string short_resolution(const std::vector<std::string> &labels, int index)
{
    const std::string label = pick(labels, index);
    return label.substr(0, label.find(' '));
}

Icon preset_icon_of(int preset)
{
    switch (preset)
    {
    case 0:
        return Icon::bolt;
    case 1:
        return Icon::gauge;
    case 2:
    case 3:
        return Icon::gem;
    default:
        return Icon::none;
    }
}

} // namespace

int Launcher::video_preset_of(int resolution, int filter, int anti_aliasing, int anisotropy) const
{
    const VideoPreset values{"", resolution, filter, anti_aliasing, anisotropy};
    const auto &presets = services_.video_presets();
    for (std::size_t i = 0; i < presets.size(); ++i)
        if (presets[i] == values)
            return static_cast<int>(i);
    return kCustom;
}

std::string Launcher::video_preset_name(int preset) const
{
    const auto &presets = services_.video_presets();
    return preset >= 0 && preset < static_cast<int>(presets.size()) ? std::string{tr(presets[static_cast<std::size_t>(preset)].name)} :
                                                                       std::string{tr("Custom")};
}

int Launcher::game_video_preset() const
{
    const GameSettings &game = game_settings_;
    if (game.resolution < 0 && game.filter < 0 && game.anti_aliasing < 0 && game.anisotropy < 0)
        return kFollowsSettings;
    return video_preset_of(game.resolution >= 0 ? game.resolution : prefs_.resolution,
                           game.filter >= 0 ? game.filter : prefs_.filter,
                           game.anti_aliasing >= 0 ? game.anti_aliasing : prefs_.anti_aliasing,
                           game.anisotropy >= 0 ? game.anisotropy : prefs_.anisotropy);
}

std::string Launcher::video_preset_detail(int preset) const
{
    const auto &presets = services_.video_presets();
    if (preset < 0 || preset >= static_cast<int>(presets.size()))
        return {};
    const VideoPreset &v = presets[static_cast<std::size_t>(preset)];
    return short_resolution(services_.resolution_labels(), v.resolution) + " · " +
           pick(services_.filter_labels(), v.filter) + " · " + anti_aliasing_name(v.anti_aliasing) + " · " +
           anisotropy_name(v.anisotropy);
}

Icon Launcher::video_preset_icon(int preset)
{
    return preset_icon_of(preset);
}

std::string Launcher::game_preset_label(bool settings) const
{
    if (settings)
        return video_preset_name(video_preset_of(prefs_.resolution, prefs_.filter, prefs_.anti_aliasing, prefs_.anisotropy));
    const int preset = game_video_preset();
    return preset == kFollowsSettings ? std::string{} : video_preset_name(preset);
}

} // namespace pe::ui
