// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// (EglantinePS5) Many small reads close together, served from a few blocks kept in memory.
//
// EDEN_FS_BLOCKS (live, looked at once a second; default 64; 0: off; up to 256): how many blocks are kept, for all files
// together, the least recently used one out first.
// EDEN_FS_BLOCK_KIB (live; default 16; 16 to 256): the size of a block. A read of more than a quarter of it goes past.
//
// Why: a read of the console's storage costs about 0.05 ms however small it is, and each goes through the encryption
// and the file tables besides. A party game makes 2,340 reads in one pause of 0.30 s (runs/jam482, 289.6
// s), 0.071 ms each, 167 ms in all, one after another on its main thread, while the guest's cores idle.
//
// A block is read whole only when a small read falls into a block that one of the last 64 missed ones fell into too: a
// game that jumps about in a large file pays nothing for it. Only for files nothing writes (a game's own data).
// With 64 blocks of 16 KiB that pause was 0.29 -> 0.22 s (blocks of 64 KiB gave 0.02 s only: each read is the longer).
// Memory: EDEN_FS_BLOCKS times EDEN_FS_BLOCK_KIB (64 of 16 KiB: 1 MiB), taken as blocks are read, given back when off.
//
// "EDEN_FS_SMALL" on stderr, once a second while there are 256 or more such reads (off as well: it says whether the
// switch could help): small reads, those that begin where the last one ended, those whose block was seen lately, and
// what came of them.

#include <cstddef>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys::BlockCache {

/// A number for a file: its blocks are found by it. Never given twice.
u64 NewKey();

/// As file.Read. `key`: this file's.
std::size_t Read(const VfsFile& file, u64 key, u8* data, std::size_t length, std::size_t offset);

} // namespace FileSys::BlockCache
