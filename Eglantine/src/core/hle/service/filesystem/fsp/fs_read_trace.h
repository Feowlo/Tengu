// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>

#include "common/common_types.h"
#include "core/file_sys/read_times.h" // EglantinePS5
#include "headless/boot_watch.h"

namespace Service::FileSystem {

enum class ReadTraceSource { Storage, File };

void RecordRead(ReadTraceSource source, u64 bytes, std::chrono::steady_clock::duration elapsed);

/// EDEN_NX2_FS_READ_TRACE=1 times the backend read of a guest storage or file read; about once a
/// second while reads happen, the log gets their count, bytes and latency percentiles.
class ReadTraceScope {
public:
    ReadTraceScope(ReadTraceSource source_, s64 bytes_) : source{source_}, bytes{bytes_}, timed{static_cast<std::size_t>(bytes_ > 0 ? bytes_ : 0)} {
        if (Enabled) {
            start = std::chrono::steady_clock::now();
        }
    }

    ~ReadTraceScope() {
        // (EglantinePS5) A start that reads files still moves (headless/boot_watch.h).
        ::Eden::BootWatch::Activity();
        if (Enabled) {
            RecordRead(source, static_cast<u64>(bytes), std::chrono::steady_clock::now() - start);
        }
    }

    /// Called before the kernel starts, once nx2_switches.txt is applied.
    static void ReadSwitch() {
        Enabled = std::getenv("EDEN_NX2_FS_READ_TRACE") != nullptr;
    }

    ReadTraceScope(const ReadTraceScope&) = delete;
    ReadTraceScope& operator=(const ReadTraceScope&) = delete;

private:
    static inline bool Enabled = std::getenv("EDEN_NX2_FS_READ_TRACE") != nullptr;

    ReadTraceSource source;
    s64 bytes;
    FileSys::ReadTimes::Game timed; // (EglantinePS5) EDEN_STORAGE_READS
    std::chrono::steady_clock::time_point start{};
};

} // namespace Service::FileSystem
