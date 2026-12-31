// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>

#include "common/common_types.h"
#include "common/game_presets.h"
#include "headless/game_profiles.h" // EglantinePS5

namespace Service::FileSystem {

/// (EglantinePS5) EDEN_FS_CARD_MBPS (live, looked at once a second; default 0): the speed in MB/s at which the reads
/// of a Switch 1 title are held back; 0: not at all, 40: as before. At 40 every read of 64 KiB or more kept the next
/// one waiting for 1.64 ms, whatever the console's storage had taken for it (0.27 ms). In runs/jam472 a party
/// game read 139 MiB in 2415 reads around one scene change: up to 4.0 s of holding back (if they were all of one
/// storage; its screen was black for 2 to 4 s) for 0.65 s of reading. A title that needs it keeps the 40 (headless/game_profiles.h).
inline s64 CardBytesPerSecond() {
    static std::atomic<s64> speed{0};
    static std::atomic<s64> look_again{0};
    const s64 now = std::chrono::steady_clock::now().time_since_epoch().count();
    if (now >= look_again.load(std::memory_order_relaxed)) {
        const char* const value = std::getenv("EDEN_FS_CARD_MBPS");
        speed.store(value != nullptr ? std::clamp<s64>(std::strtoll(value, nullptr, 10), 0, 100'000) * 1'000'000 : 0,
                    std::memory_order_relaxed);
        look_again.store(now + std::chrono::steady_clock::duration{std::chrono::seconds{1}}.count(),
                         std::memory_order_relaxed);
    }
    return speed.load(std::memory_order_relaxed);
}

/// The emulated storage speed of a title's IStorage reads: each read holds back the next one by
/// the time its charged bytes take at bytes_per_second.
struct ReadThrottle {
    s64 bytes_per_second{};
    s64 max_charged_bytes{};
    bool card{}; ///< (EglantinePS5) a Switch 1 title that EDEN_FS_CARD_MBPS speaks for

    // The 40 MB/s throttle emulates a Switch 1 card (Eden cbd4cf2d8c, a football game' intro), and
    // only a read's first 64 KiB count. Switch 2 storage is many times faster, and a Switch 2
    // title that streams a movie with hundreds of reads a second (an adventure game's opening:
    // 300-460) sleeps most of each second on the thread that also hands decoder images back, so
    // its video falls seconds behind.
    // A field Warriors: Age of Imprisonment does not survive reads that complete with no delay at
    // all: from ~8 s into boot it follows null and wild pointers and never leaves its first
    // loading screen. It boots at 100 and 200 MB/s, not at 300 or 400 (upstream 45d1fdbdf4).
    // Its reads are charged in full: with the 64 KiB cap a large read took only as long as the
    // host needed, so a host page cache that still held the game from its first run could hang
    // every later boot until a reboot (#1999).
    static constexpr ReadThrottle For(bool switch2, u64 base_program_id) {
        if (!switch2) {
            return {40'000'000, 64 * 1024, !::Eden::GameProfiles::NeedsCardSpeedReads(base_program_id)};
        }
        if (base_program_id == Settings::HyruleWarriorsProgramId) {
            return {100'000'000, std::numeric_limits<s64>::max()};
        }
        return {};
    }

    /// (EglantinePS5) What holds now for a throttle made at the storage's opening.
    ReadThrottle Now() const {
        return card ? ReadThrottle{CardBytesPerSecond(), max_charged_bytes, true} : *this;
    }

    constexpr std::chrono::nanoseconds Delay(s64 length) const {
        if (bytes_per_second <= 0) {
            return {};
        }
        const s64 charged = std::clamp<s64>(length, 0, max_charged_bytes);
        return std::chrono::nanoseconds{charged / bytes_per_second * 1'000'000'000 +
                                        charged % bytes_per_second * 1'000'000'000 /
                                            bytes_per_second};
    }
};

} // namespace Service::FileSystem
