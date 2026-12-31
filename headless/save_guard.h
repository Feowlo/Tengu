// SPDX-License-Identifier: GPL-3.0-or-later
// A game's save data as it was when the game last started, kept in /data/Tengu/backup/last-start/<user>/<title>. A game writes straight into
// its save, so a crash in the middle of saving can leave half of one, where the original console goes back to the last whole one. One copy a
// game, replaced at its next start; to go back, its content is copied over the save folder's.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

namespace Eden::SaveGuard {
inline constexpr std::uintmax_t kMost = 256ull << 20; // a larger save is not copied: the start would wait for it

// false: nothing was copied (no save yet, too large, or no room); the copy that was there stays.
inline bool Keep(const std::filesystem::path& save, const std::filesystem::path& copy) {
    namespace fs = std::filesystem;
    std::error_code error;
    std::uintmax_t bytes = 0;
    bool any = false;
    for (fs::recursive_directory_iterator at(save, error), end; !error && at != end; at.increment(error)) {
        std::error_code one;
        if (!at->is_regular_file(one)) continue;
        bytes += at->file_size(one);
        if (one) return false;
        any = true;
    }
    if (error || !any || bytes == 0 || bytes > kMost) return false;
    const fs::path fresh = copy.string() + ".new", old = copy.string() + ".old";
    fs::remove_all(fresh, error);
    fs::create_directories(copy.parent_path(), error);
    fs::copy(save, fresh, fs::copy_options::recursive, error);
    if (error) {
        std::error_code ignored;
        fs::remove_all(fresh, ignored);
        return false;
    }
    fs::remove_all(old, error);
    if (fs::exists(copy, error)) fs::rename(copy, old, error);
    if (!error) fs::rename(fresh, copy, error);
    if (error) {
        std::error_code ignored;
        if (!fs::exists(copy, ignored)) fs::rename(old, copy, ignored);
        return false;
    }
    fs::remove_all(old, error);
    return true;
}
} // namespace Eden::SaveGuard
