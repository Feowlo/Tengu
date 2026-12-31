// SPDX-License-Identifier: GPL-3.0-or-later
// Which settings that can make a game run worse the player changed for it (game_reports_notice.h, kSettings), for the reports on how
// well games run. What the app itself sets for a game is not named. Checked on the PC (preferences_check.cpp).
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "game_reports_notice.h"
#include "settings_store.h"

namespace Eden::GameReports {

inline std::vector<std::string> ChangedSettings(std::uint64_t title, const std::string& file = SettingsFile()) {
    const PerformanceSettings now = LoadPerformance(title, file), usual = LoadPerformance(title, std::string{}); // (no file: the app's own)
    const auto video = PreferencesFor(title, file);
    const bool changed[] = {now.fast_gpu && !usual.fast_gpu,
                            now.unsafe_cpu && !usual.unsafe_cpu,
                            now.unsafe_dma && !usual.unsafe_dma,
                            !now.reactive_flushing && usual.reactive_flushing,
                            now.skip_invalidation && !usual.skip_invalidation,
                            !now.async_shaders && usual.async_shaders,
                            !LoadFixes(file).direct_renderer,
                            video.backend != GraphicsBackend::Vulkan,
                            video.resolution > kNativeResolution,
                            video.refresh > 0};
    static_assert(std::size(changed) == std::size(kSettings));
    std::vector<std::string> names;
    for (std::size_t i = 0; i < std::size(changed); ++i)
        if (changed[i]) names.emplace_back(kSettings[i]);
    return names;
}

} // namespace Eden::GameReports
