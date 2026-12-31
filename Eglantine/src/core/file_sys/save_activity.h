// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/common_types.h"

namespace FileSys::SaveActivity {

// When a game last wrote to one of its files, and whether it has committed since: leaving a game
// waits a moment for a save that is being written.
inline std::atomic<s64> last_write_ms{0};
inline std::atomic<bool> uncommitted{false};

inline s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
inline void Wrote() {
    last_write_ms.store(NowMs(), std::memory_order_relaxed);
    uncommitted.store(true, std::memory_order_relaxed);
}
inline void Committed() {
    uncommitted.store(false, std::memory_order_relaxed);
}
inline bool Busy(bool exit_locked) {
    const s64 quiet = NowMs() - last_write_ms.load(std::memory_order_relaxed);
    return (uncommitted.load(std::memory_order_relaxed) && quiet < 1500) ||
           (exit_locked && quiet < 2500);
}

} // namespace FileSys::SaveActivity
