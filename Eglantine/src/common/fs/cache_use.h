// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <span>

#include "common/common_types.h"

// (EglantinePS5) When a cache was last really used: for the startup sweep that removes per-game cache
// folders nobody used for EDEN_CACHE_STALE_DAYS (RemoveStaleCaches), and for caches evicted least recently
// used first by modification time, which reads alone do not change.
namespace Common::FS {

/// The file in a per-game cache folder whose modification time is the folder's last use.
inline constexpr const char* CacheUseMarkerName = ".last_used";

/// Marks the per-game cache folder `folder` used now (its CacheUseMarkerName file is written). Call
/// where the cache is really read from or written to, not where it is merely opened or scanned. The
/// write is done on a background thread, at most once an hour per path in this process, so a hot
/// path may call this at its first hit.
void MarkCacheFolderUsed(const std::filesystem::path& folder);

/// The same for a cache that is a group of files: `marker` (created when missing) is written.
void MarkCacheUseFile(const std::filesystem::path& marker);

/// Sets an existing file's modification time to now, on the same thread and as rarely: a read of a
/// cache whose least recently used order is by modification time.
void TouchCacheFile(const std::filesystem::path& file);

/// Waits up to `timeout` until the marks asked for so far are written (tests). True when they are.
bool FlushCacheUse(std::chrono::milliseconds timeout);

struct StaleCacheRoot {
    std::filesystem::path dir;
    /// false: the per-game caches are folders named after the title (16 hex digits, optionally a dot
    /// and a suffix after them). true: they are groups of files named after the title, a dot and a kind.
    bool file_groups;
};

/// Removes the per-game caches under `roots` that nobody used for `days` days (0: none). A folder's
/// last use is the newer of its CacheUseMarkerName file's and its own modification time (a file added,
/// renamed into or removed from it); a folder without a marker counts as used when its newest entry was
/// last written, and gets a marker of that time. A group of files' last use is its newest file's. Each
/// removal is logged at Info. Returns the bytes removed.
u64 RemoveStaleCaches(std::span<const StaleCacheRoot> roots, unsigned days);

} // namespace Common::FS
