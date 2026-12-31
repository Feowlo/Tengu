// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5: where the front end's achievements (headless/achievements) hear of the game. Called on the game's
// service threads: whoever is behind these only takes a note. Empty: nothing happens.
#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string_view>

namespace Core::AchievementHooks {

// The game committed a save data folder (its host path). Its files are closed by then.
inline std::atomic<void (*)(std::string_view save_dir) noexcept> save_committed{nullptr};
// The game made a play report: its name, and its data in MessagePack.
inline std::atomic<void (*)(std::uint64_t title, std::span<const std::uint8_t> name, std::span<const std::uint8_t> data) noexcept>
    play_report{nullptr};

inline void SaveCommitted(std::string_view save_dir) noexcept {
    if (const auto hook = save_committed.load(std::memory_order_acquire); hook && !save_dir.empty()) hook(save_dir);
}
inline void PlayReport(std::uint64_t title, std::span<const std::uint8_t> name, std::span<const std::uint8_t> data) noexcept {
    if (const auto hook = play_report.load(std::memory_order_acquire)) hook(title, name, data);
}

} // namespace Core::AchievementHooks
