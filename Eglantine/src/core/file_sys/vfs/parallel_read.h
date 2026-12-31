// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// (EglantinePS5) One large read of a host file, read in parts by several threads at once.
//
// EDEN_FS_PARALLEL (live, looked at once a second; default 0: off; 1 to 6): the helper threads beside the reader.
// EDEN_FS_PARALLEL_KIB (live; default 64): the size of a part; a read of less than two parts stays whole.
//
// Why: a read of the console's storage costs one thread about 0.05 ms and 2.4 ms a MiB, whatever its size (0.68 ms for
// 216 KiB, 0.47 ms for 105 KiB, runs/oot475; 2.7 ms a MiB, runs/res472): ~400 MiB/s, far under what the storage can
// give, so the time is mostly the system's work on the reading thread. Games read 100 to 350 KiB at a time while they
// load, one read after another: 2.7 of 10 s in an adventure game, 4.4 of 10 s in a party game.
// Whether the system lets reads of one file run side by side is what the first run has to show: "disk" in the
// EDEN_STORAGE_READS lines (core/file_sys/read_times.h) is the time the reader spent, helpers or not.
//
// The threads start with the first such read and sleep between reads. Memory: their stacks; the parts are read
// straight to where they belong.

#include <cstddef>

#include "common/common_types.h"

namespace Common::FS {
class IOFile;
}

namespace FileSys {

/// As IOFile::ReadAt: the bytes read (up to the first gap), or SIZE_MAX when there is no positional read here.
std::size_t ReadAtInParallel(const Common::FS::IOFile& file, u8* data, std::size_t length, s64 offset);

} // namespace FileSys
